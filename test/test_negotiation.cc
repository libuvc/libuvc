/** @file test_negotiation.cc
 * @brief Tests for the errors of stream negotiation in src/stream.c.
 *
 * Whether a claim or a probe request fails is up to libusb, so this file
 * stands in for the three libusb functions that negotiation calls.
 */
#include <gtest/gtest.h>

#include <cstring>

#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

namespace {

/** What the stand-ins below return, and how often they were asked. */
struct {
  int claim[3];  /* by interface number */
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

  uint32_t intervals_[2] = {333333, 0};
  uvc_frame_desc_t frame_{};
  uvc_format_desc_t format_{};
  uvc_streaming_interface_t stream_if_{}, second_if_{};
  uvc_device_info_t info_{};
  uvc_device_handle_t devh_{};
  uvc_stream_ctrl_t ctrl_{};
};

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

/** One interface is taken, but another one has the mode as well. */
TEST_F(NegotiationTest, ClaimErrorDoesNotHideAnotherInterface) {
  AddSecondInterface();
  camera.claim[1] = LIBUSB_ERROR_BUSY;

  EXPECT_EQ(Negotiate(30), UVC_SUCCESS);
  EXPECT_EQ(ctrl_.bInterfaceNumber, 2);
}

/** With every interface taken, the first error is the one reported. */
TEST_F(NegotiationTest, FirstClaimErrorIsReturned) {
  AddSecondInterface();
  camera.claim[1] = LIBUSB_ERROR_BUSY;
  camera.claim[2] = LIBUSB_ERROR_ACCESS;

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
