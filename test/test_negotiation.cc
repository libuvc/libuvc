/** @file test_negotiation.cc
 * @brief Tests for stream negotiation and the lifetime of its interface claims.
 *
 * Whether a claim or a probe request fails is up to libusb, so this file
 * stands in for the libusb calls used to negotiate, stream and close.
 */
#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

namespace {

/** Responses and interface operations in the order libusb sees them. */
struct {
  int claim[32];  /* by interface number */
  std::vector<std::pair<char, int>> operations;
  size_t submitted;
  std::vector<libusb_transfer *> cancelled;
  std::thread events;
  int set_cur;
  int get_cur;
  int requests;
  unsigned char probe[48];
} camera;

}  // namespace

extern "C" {

int LIBUSB_CALL libusb_detach_kernel_driver(libusb_device_handle *, int) {
  return LIBUSB_ERROR_NOT_FOUND;
}

int LIBUSB_CALL libusb_claim_interface(libusb_device_handle *, int number) {
  return camera.claim[number];
}

int LIBUSB_CALL libusb_set_interface_alt_setting(libusb_device_handle *, int, int alt) {
  EXPECT_EQ(alt, 0);
  return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_release_interface(libusb_device_handle *, int number) {
  camera.operations.emplace_back('R', number);
  return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_attach_kernel_driver(libusb_device_handle *, int number) {
  camera.operations.emplace_back('A', number);
  return LIBUSB_SUCCESS;
}

void LIBUSB_CALL libusb_close(libusb_device_handle *) {
  camera.operations.emplace_back('C', 0);
}

void LIBUSB_CALL libusb_unref_device(libusb_device *) {}

int LIBUSB_CALL libusb_submit_transfer(libusb_transfer *) {
  ++camera.submitted;
  return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_cancel_transfer(libusb_transfer *transfer) {
  // Stop holds the callback mutex. Deliver cancellations asynchronously.
  camera.cancelled.push_back(transfer);
  if (camera.cancelled.size() == camera.submitted) {
    camera.events = std::thread([] {
      for (auto *pending : camera.cancelled) {
        pending->status = LIBUSB_TRANSFER_CANCELLED;
        pending->callback(pending);
      }
    });
  }
  return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_clear_halt(libusb_device_handle *, unsigned char) {
  return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_control_transfer(libusb_device_handle *, uint8_t,
                                        uint8_t request, uint16_t, uint16_t,
                                        unsigned char *data, uint16_t length,
                                        unsigned int) {
  ++camera.requests;

  switch (request) {
  case UVC_SET_CUR:
    if (camera.set_cur < 0)
      return camera.set_cur;
    std::memcpy(camera.probe, data, length);
    return length;
  case UVC_GET_CUR:
    if (camera.get_cur < 0)
      return camera.get_cur;
    std::memcpy(data, camera.probe, length);
    return length;
  default:  /* some cameras don't answer GET_MAX */
    return LIBUSB_ERROR_PIPE;
  }
}

}  // extern "C"

namespace {

/** A camera with one 640x480 YUYV frame, at 30 fps. */
class NegotiationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static const uint8_t yuyv[16] = {'Y', 'U', 'Y', '2', 0x00, 0x00, 0x10, 0x00,
                                     0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b,
                                     0x71};
    camera = {};

    frame_.prev = &frame_;
    frame_.parent = &format_;
    frame_.bFrameIndex = 1;
    frame_.wWidth = 640;
    frame_.wHeight = 480;
    frame_.intervals = intervals_;

    format_.prev = &format_;
    format_.parent = &stream_if_;
    format_.bFormatIndex = 1;
    std::memcpy(format_.guidFormat, yuyv, sizeof(yuyv));
    format_.frame_descs = &frame_;

    stream_if_.prev = &stream_if_;
    stream_if_.bInterfaceNumber = 1;
    stream_if_.format_descs = &format_;

    info_.stream_ifs = &stream_if_;
    ctx_.num_transfer_bufs = LIBUVC_NUM_TRANSFER_BUFS;  /* as uvc_init() */
    dev_.ctx = &ctx_;
    devh_.dev = &dev_;
    devh_.info = &info_;
  }

  /** Add interface 2, which has the same modes as interface 1. */
  void AddSecondInterface() {
    second_if_.bInterfaceNumber = 2;
    second_if_.format_descs = &format_;
    second_if_.prev = &stream_if_;
    stream_if_.next = &second_if_;
    stream_if_.prev = &second_if_;
  }

  uvc_error_t Negotiate(int fps) {
    return uvc_get_stream_ctrl_format_size(&devh_, &ctrl_, UVC_FRAME_FORMAT_YUYV,
                                           640, 480, fps);
  }

  /** Close heap copies because uvc_close frees the handle and its descriptors. */
  void Close() {
    uvc_context_t ctx{};
    uvc_device_t dev{};
    dev.ctx = &ctx;
    dev.ref = 2;  // The caller keeps one reference.
    auto *handle = static_cast<uvc_device_handle_t *>(std::malloc(sizeof(devh_)));
    *handle = devh_;
    ASSERT_EQ(pthread_mutex_init(&handle->status_mutex, nullptr), 0);
    handle->dev = &dev;
    handle->info = static_cast<uvc_device_info_t *>(std::calloc(1, sizeof(info_)));
    handle->info->ctrl_if = info_.ctrl_if;
    ctx.open_devices = handle->prev = handle;
    uvc_close(handle);
  }

  uint32_t intervals_[2] = {333333, 0};
  uvc_frame_desc_t frame_{};
  uvc_format_desc_t format_{};
  uvc_streaming_interface_t stream_if_{}, second_if_{};
  uvc_device_info_t info_{};
  uvc_context_t ctx_{};
  uvc_device_t dev_{};
  uvc_device_handle_t devh_{};
  uvc_stream_ctrl_t ctrl_{};
};

using Operations = decltype(camera.operations);

TEST_F(NegotiationTest, CloseDoesNotReleaseAStoppedStreamTwice) {
  libusb_interface_descriptor alt{};
  alt.bInterfaceNumber = 1;
  libusb_interface interface{&alt, 1};
  libusb_config_descriptor config{};
  config.bNumInterfaces = 1;
  config.interface = &interface;
  info_.config = &config;
  devh_.claimed = 1u;
  ctrl_.dwMaxVideoFrameSize = 640 * 480 * 2;
  ctrl_.dwMaxPayloadTransferSize = 512;
  ASSERT_EQ(Negotiate(30), UVC_SUCCESS);
  ASSERT_EQ(uvc_start_streaming(&devh_, &ctrl_, nullptr, nullptr, 0), UVC_SUCCESS);
  uvc_stop_streaming(&devh_);
  camera.events.join();
  EXPECT_EQ(camera.operations, (Operations{{'R', 1}, {'A', 1}}));
  Close();
  EXPECT_EQ(camera.operations, (Operations{{'R', 1}, {'A', 1}, {'R', 0}, {'A', 0}, {'C', 0}}));
}

TEST_F(NegotiationTest, CloseWithoutNegotiationReleasesOnlyControl) {
  devh_.claimed = 1u;
  Close();
  EXPECT_EQ(camera.operations, (Operations{{'R', 0}, {'A', 0}, {'C', 0}}));
}

TEST_F(NegotiationTest, CloseWithoutStartingReleasesControlLast) {
  devh_.claimed = 1u;
  ASSERT_EQ(Negotiate(30), UVC_SUCCESS);
  Close();
  EXPECT_EQ(camera.operations, (Operations{{'R', 1}, {'A', 1}, {'R', 0}, {'A', 0}, {'C', 0}}));
}

TEST_F(NegotiationTest, CloseReleasesEveryNegotiatedInterfaceControlLast) {
  info_.ctrl_if.bInterfaceNumber = 2;
  devh_.claimed = 1u << 2;  // VideoControl, claimed at open.

  // A second interface, numbered above VideoControl, is the only one at 60 fps.
  uint32_t intervals[2] = {166666, 0};
  uvc_frame_desc_t frame = frame_;
  uvc_format_desc_t format = format_;
  frame.prev = &frame;
  frame.parent = &format;
  frame.intervals = intervals;
  format.prev = &format;
  format.parent = &second_if_;
  format.frame_descs = &frame;
  AddSecondInterface();
  second_if_.bInterfaceNumber = 30;
  second_if_.format_descs = &format;

  ASSERT_EQ(Negotiate(30), UVC_SUCCESS);
  camera.set_cur = LIBUSB_ERROR_PIPE;  // A refused probe keeps its claim.
  ASSERT_EQ(Negotiate(60), UVC_ERROR_PIPE);
  Close();
  EXPECT_EQ(camera.operations, (Operations{{'R', 1}, {'A', 1}, {'R', 30}, {'A', 30},
                                           {'R', 2}, {'A', 2}, {'C', 0}}));
}

/** GET_MAX is optional: a camera that doesn't answer it still works. */
TEST_F(NegotiationTest, SucceedsWithoutGetMax) {
  EXPECT_EQ(Negotiate(30), UVC_SUCCESS);
  EXPECT_EQ(ctrl_.dwFrameInterval, 333333u);
}

/** Another program has the camera: say so, and send it nothing. */
TEST_F(NegotiationTest, ClaimErrorIsReturned) {
  camera.claim[1] = LIBUSB_ERROR_BUSY;

  EXPECT_EQ(Negotiate(30), UVC_ERROR_BUSY);
  EXPECT_EQ(camera.requests, 0);
}

TEST_F(NegotiationTest, ClaimErrorIsReturnedEvenIfAnotherInterfaceHasTheMode) {
  AddSecondInterface();
  camera.claim[1] = LIBUSB_ERROR_BUSY;

  EXPECT_EQ(Negotiate(30), UVC_ERROR_BUSY);
  EXPECT_EQ(camera.requests, 0);
}

/* A failed request leaves the control block as it was, i.e. equal to what
 * was asked for, and that used to pass for a successful negotiation. */
TEST_F(NegotiationTest, ProbeSetErrorIsReturned) {
  camera.set_cur = LIBUSB_ERROR_NO_DEVICE;

  EXPECT_EQ(Negotiate(30), UVC_ERROR_NO_DEVICE);
}

TEST_F(NegotiationTest, ProbeGetErrorIsReturned) {
  camera.get_cur = LIBUSB_ERROR_PIPE;

  EXPECT_EQ(Negotiate(30), UVC_ERROR_PIPE);
}

/* 10000000 / -30 wraps to an interval of about 429 s, which this range
 * includes. */
TEST_F(NegotiationTest, NegativeRateIsRefused) {
  frame_.intervals = nullptr;
  frame_.dwMinFrameInterval = 333333;
  frame_.dwMaxFrameInterval = 0xffffffff;
  frame_.dwFrameIntervalStep = 0;

  EXPECT_EQ(Negotiate(-30), UVC_ERROR_INVALID_PARAM);
  EXPECT_EQ(camera.requests, 0);
}

}  // namespace
