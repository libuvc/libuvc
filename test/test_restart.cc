/** @file test_restart.cc
 * @brief Tests for stopping a stream and starting it again, in src/stream.c.
 *
 * uvc_stream_start() numbers the frames from 1 on every start. Frames are
 * handed over by number: uvc_stream_get_frame() returns a frame only if its
 * number is higher than the last one it returned, and the callback thread
 * only if it differs from the last one it delivered.
 *
 * Nothing here needs USB. This file stands in for the few libusb functions
 * that starting and stopping a stream call, and the tests complete the
 * transfers themselves.
 */
#include <gtest/gtest.h>

#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

namespace {

/** Threads that complete cancelled transfers, as libusb's event thread would.
 * uvc_stream_stop() waits for them with the stream's lock held. */
std::vector<std::thread> cancellers;

/** Answers a request to clear an endpoint's halt, if set. */
std::function<int(unsigned char endpoint)> on_clear_halt;

/** Answers a commit with an error or 0, if set. */
std::function<int(const std::vector<uint8_t> &)> on_commit;

}  // namespace

extern "C" {

int LIBUSB_CALL libusb_submit_transfer(struct libusb_transfer *) { return 0; }

int LIBUSB_CALL libusb_cancel_transfer(struct libusb_transfer *transfer) {
  cancellers.emplace_back([transfer] {
    transfer->status = LIBUSB_TRANSFER_CANCELLED;
    transfer->actual_length = 0;
    transfer->callback(transfer);
  });
  return 0;
}

int LIBUSB_CALL libusb_clear_halt(libusb_device_handle *,
                                  unsigned char endpoint) {
  return on_clear_halt ? on_clear_halt(endpoint) : 0;
}

int LIBUSB_CALL libusb_control_transfer(libusb_device_handle *, uint8_t,
                                        uint8_t request, uint16_t value,
                                        uint16_t, unsigned char *data,
                                        uint16_t length, unsigned int) {
  EXPECT_EQ(request, UVC_SET_CUR);
  EXPECT_EQ(value, UVC_VS_COMMIT_CONTROL << 8);
  int ret = on_commit ? on_commit({data, data + length}) : 0;
  return ret < 0 ? ret : length;
}

int LIBUSB_CALL libusb_set_interface_alt_setting(libusb_device_handle *, int,
                                                 int) {
  return 0;
}

}  // extern "C"

namespace {

constexpr uint16_t kWidth = 4, kHeight = 2;
constexpr uint32_t kFrameBytes = kWidth * kHeight * 2; /* YUYV */

/** A bulk camera with one 4x2 YUYV frame, and a stream opened on it. */
class RestartTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static const uint8_t yuyv[16] = {'Y', 'U', 'Y', '2', 0x00, 0x00, 0x10, 0x00,
                                     0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b,
                                     0x71};
    cancellers.clear();
    on_clear_halt = nullptr;
    on_commit = nullptr;

    frame_.prev = &frame_;
    frame_.parent = &format_;
    frame_.bFrameIndex = 1;
    frame_.wWidth = kWidth;
    frame_.wHeight = kHeight;

    format_.prev = &format_;
    format_.parent = &stream_if_;
    format_.bFormatIndex = 1;
    std::memcpy(format_.guidFormat, yuyv, sizeof(yuyv));
    format_.frame_descs = &frame_;

    stream_if_.prev = &stream_if_;
    stream_if_.bInterfaceNumber = 1;
    stream_if_.bEndpointAddress = 0x81;
    stream_if_.format_descs = &format_;

    /* One altsetting: a bulk interface. */
    altsetting_.bInterfaceNumber = 1;
    interface_.altsetting = &altsetting_;
    interface_.num_altsetting = 1;
    config_.bNumInterfaces = 1;
    config_.interface = &interface_;

    info_.config = &config_;
    info_.stream_ifs = &stream_if_;
    devh_.info = &info_;

    strmh_.devh = &devh_;
    strmh_.stream_if = &stream_if_;
    strmh_.cur_ctrl.bFormatIndex = 1;
    strmh_.cur_ctrl.bFrameIndex = 1;
    strmh_.cur_ctrl.dwMaxVideoFrameSize = kFrameBytes;
    strmh_.cur_ctrl.dwMaxPayloadTransferSize = 64;
    outbuf_.resize(kFrameBytes);
    holdbuf_.resize(kFrameBytes);
    meta_outbuf_.resize(LIBUVC_XFER_META_BUF_SIZE);
    meta_holdbuf_.resize(LIBUVC_XFER_META_BUF_SIZE);
    strmh_.outbuf = outbuf_.data();
    strmh_.holdbuf = holdbuf_.data();
    strmh_.meta_outbuf = meta_outbuf_.data();
    strmh_.meta_holdbuf = meta_holdbuf_.data();
    /* As uvc_stream_open_ctrl() does with the context default. */
    transfers_.resize(LIBUVC_NUM_TRANSFER_BUFS);
    transfer_bufs_.resize(LIBUVC_NUM_TRANSFER_BUFS);
    strmh_.num_transfer_bufs = LIBUVC_NUM_TRANSFER_BUFS;
    strmh_.transfers = transfers_.data();
    strmh_.transfer_bufs = transfer_bufs_.data();
    pthread_mutex_init(&strmh_.cb_mutex, nullptr);
    pthread_cond_init(&strmh_.cb_cond, nullptr);
  }

  void TearDown() override {
    if (strmh_.running)
      Stop();
    free(strmh_.frame.data);
    free(strmh_.frame.metadata);
    pthread_cond_destroy(&strmh_.cb_cond);
    pthread_mutex_destroy(&strmh_.cb_mutex);
  }

  uvc_error_t Start(uvc_frame_callback_t *cb = nullptr) {
    fid_ = 0;
    return uvc_stream_start(&strmh_, cb, this, 0);
  }

  void Stop() {
    EXPECT_EQ(uvc_stream_stop(&strmh_), UVC_SUCCESS);
    for (auto &t : cancellers)
      t.join();
    cancellers.clear();
  }

  /** The camera sends @p bytes of image data, every byte @p fill, in one
   * payload, ending the frame if @p eof. @p meta bytes of metadata, every
   * byte @p fill too, follow the two-byte header if given. */
  void SendPayload(uint8_t fill, size_t bytes, bool eof, size_t meta = 0) {
    struct libusb_transfer *transfer = strmh_.transfers[0];
    ASSERT_NE(transfer, nullptr);
    transfer->buffer[0] = static_cast<uint8_t>(2 + meta);
    transfer->buffer[1] = UVC_STREAM_EOH | (eof ? UVC_STREAM_EOF : 0) | fid_;
    std::memset(transfer->buffer + 2, fill, meta + bytes);
    transfer->actual_length = static_cast<int>(2 + meta + bytes);
    transfer->status = LIBUSB_TRANSFER_COMPLETED;
    transfer->callback(transfer);
    if (eof)
      fid_ ^= UVC_STREAM_FID;
  }

  /** The camera sends a whole frame, every byte @p fill, in one payload. */
  void SendFrame(uint8_t fill) { SendPayload(fill, kFrameBytes, true); }

  /** Poll without waiting: the frame's first byte, or -1 without a frame.
   * A frame must be whole and of a single fill. */
  int Poll() {
    uvc_frame_t *frame = nullptr;
    EXPECT_EQ(uvc_stream_get_frame(&strmh_, &frame, -1), UVC_SUCCESS);
    if (!frame)
      return -1;
    const uint8_t *data = static_cast<uint8_t *>(frame->data);
    EXPECT_EQ(frame->data_bytes, kFrameBytes);
    EXPECT_EQ(std::vector<uint8_t>(data, data + frame->data_bytes),
              std::vector<uint8_t>(frame->data_bytes, data[0]));
    return data[0];
  }

  uvc_frame_desc_t frame_{};
  uvc_format_desc_t format_{};
  uvc_streaming_interface_t stream_if_{};
  struct libusb_interface_descriptor altsetting_{};
  struct libusb_interface interface_{};
  struct libusb_config_descriptor config_{};
  uvc_device_info_t info_{};
  uvc_device_handle_t devh_{};
  uvc_stream_handle_t strmh_{};
  std::vector<uint8_t> outbuf_, holdbuf_, meta_outbuf_, meta_holdbuf_;
  std::vector<struct libusb_transfer *> transfers_;
  std::vector<uint8_t *> transfer_bufs_;
  uint8_t fid_ = 0;

 public:
  /* What the callback received: each frame's first byte. */
  std::mutex cb_lock_;
  std::condition_variable cb_cond_;
  std::vector<int> received_;
};

/** The frames of a new run are numbered from 1 again, so the polling thread
 * used to take them for older than the last one it returned, from the
 * previous run, and returned no frame until the new run caught up. */
TEST_F(RestartTest, PollingGetsTheFramesOfTheNextRun) {
  ASSERT_EQ(Start(), UVC_SUCCESS);
  for (uint8_t fill = 0x10; fill < 0x13; ++fill) {
    SendFrame(fill);
    EXPECT_EQ(Poll(), fill);
  }
  Stop();

  ASSERT_EQ(Start(), UVC_SUCCESS);
  EXPECT_EQ(Poll(), -1);
  SendFrame(0x20);
  EXPECT_EQ(Poll(), 0x20);
  EXPECT_EQ(strmh_.frame.sequence, 1u);
  EXPECT_EQ(Poll(), -1);
}

/** A frame that the previous run left unpolled is not returned by the next
 * one, before it has sent any frame. */
TEST_F(RestartTest, PollingDoesNotGetTheLastRunsFrame) {
  ASSERT_EQ(Start(), UVC_SUCCESS);
  SendFrame(0x10);
  Stop();

  ASSERT_EQ(Start(), UVC_SUCCESS);
  EXPECT_EQ(Poll(), -1);
  SendFrame(0x20);
  EXPECT_EQ(Poll(), 0x20);
}

/** A stop in the middle of a frame left its first half in the frame buffer,
 * and the next run's first frame was written after it. Its metadata too. */
TEST_F(RestartTest, HalfFrameIsNotContinuedByTheNextRun) {
  ASSERT_EQ(Start(), UVC_SUCCESS);
  SendPayload(0x10, kFrameBytes / 2, false, 4);
  Stop();

  ASSERT_EQ(Start(), UVC_SUCCESS);
  SendPayload(0x20, kFrameBytes, true, 4);
  EXPECT_EQ(Poll(), 0x20);
  ASSERT_EQ(strmh_.frame.metadata_bytes, 4u);
  EXPECT_EQ(static_cast<uint8_t *>(strmh_.frame.metadata)[0], 0x20);
}

/** If the next run's first frame has the other frame ID, the half frame
 * from the last run used to be returned as a frame of its own. */
TEST_F(RestartTest, HalfFrameIsNotReturnedByTheNextRun) {
  ASSERT_EQ(Start(), UVC_SUCCESS);
  SendPayload(0x10, kFrameBytes / 2, false);
  Stop();

  ASSERT_EQ(Start(), UVC_SUCCESS);
  fid_ = UVC_STREAM_FID;
  SendPayload(0x20, kFrameBytes / 2, false);
  EXPECT_EQ(Poll(), -1);
  SendPayload(0x20, kFrameBytes / 2, true);
  EXPECT_EQ(Poll(), 0x20);
}

/** A bulk camera was not told that its stream had stopped, and a Sony FX30 then
 * gave no picture at the next start. Clear its endpoint's halt once all
 * transfers have ended. The stop succeeds whatever the camera answers. An
 * isochronous camera doesn't get the request. */
TEST_F(RestartTest, StopClearsTheHaltOfABulkEndpoint) {
  std::vector<int> cleared;
  int answer = LIBUSB_SUCCESS;
  on_clear_halt = [&](unsigned char endpoint) {
    for (auto *transfer : transfers_)
      EXPECT_EQ(transfer, nullptr);
    cleared.push_back(endpoint);
    return answer;
  };

  ASSERT_EQ(Start(), UVC_SUCCESS);
  EXPECT_EQ(cleared, std::vector<int>());
  Stop();
  EXPECT_EQ(cleared, std::vector<int>{0x81});

  answer = LIBUSB_ERROR_PIPE;
  ASSERT_EQ(Start(), UVC_SUCCESS);
  Stop();
  EXPECT_EQ(cleared, (std::vector<int>{0x81, 0x81}));

  /* A second altsetting makes the interface isochronous. */
  struct libusb_endpoint_descriptor endpoint{};
  endpoint.bEndpointAddress = 0x81;
  endpoint.wMaxPacketSize = 64;
  struct libusb_interface_descriptor altsettings[] = {altsetting_, altsetting_};
  altsettings[1].bAlternateSetting = 1;
  altsettings[1].bNumEndpoints = 1;
  altsettings[1].endpoint = &endpoint;
  interface_.altsetting = altsettings;
  interface_.num_altsetting = 2;
  cleared.clear();
  ASSERT_EQ(Start(), UVC_SUCCESS);
  Stop();
  EXPECT_EQ(cleared, std::vector<int>());
}

/** A bulk camera may end its stream when the halt is cleared, and then only a
 * commit starts it again. So the next start sends the format again, unless the
 * application just did. If the camera refuses it, the start fails, and the next
 * one tries again. A camera that refused to clear the halt gets no commit. */
TEST_F(RestartTest, BulkRestartCommitsTheFormatAgain) {
  std::vector<std::vector<uint8_t>> commits;
  int answer = 0;
  on_commit = [&](const std::vector<uint8_t> &data) {
    for (auto *transfer : transfers_)
      EXPECT_EQ(transfer, nullptr);
    commits.push_back(data);
    return answer;
  };
  uvc_stream_ctrl_t ctrl = strmh_.cur_ctrl;
  ctrl.bInterfaceNumber = 1;
  ctrl.dwFrameInterval = 333333;

  ASSERT_EQ(uvc_stream_ctrl(&strmh_, &ctrl), UVC_SUCCESS);
  ASSERT_EQ(Start(), UVC_SUCCESS);
  Stop();
  EXPECT_EQ(commits.size(), 1u);

  ASSERT_EQ(Start(), UVC_SUCCESS);
  ASSERT_EQ(commits.size(), 2u);
  EXPECT_EQ(commits[1], commits[0]);
  Stop();

  ASSERT_EQ(uvc_stream_ctrl(&strmh_, &ctrl), UVC_SUCCESS);
  ASSERT_EQ(Start(), UVC_SUCCESS);
  EXPECT_EQ(commits.size(), 3u);
  Stop();

  answer = LIBUSB_ERROR_PIPE;
  EXPECT_EQ(Start(), UVC_ERROR_PIPE);
  EXPECT_FALSE(strmh_.running);
  EXPECT_EQ(commits.size(), 4u);
  answer = 0;
  ASSERT_EQ(Start(), UVC_SUCCESS);
  EXPECT_EQ(commits.size(), 5u);

  on_clear_halt = [](unsigned char) { return LIBUSB_ERROR_PIPE; };
  Stop();
  ASSERT_EQ(Start(), UVC_SUCCESS);
  EXPECT_EQ(commits.size(), 5u);
}

void Received(uvc_frame_t *frame, void *ptr) {
  auto *test = static_cast<RestartTest *>(ptr);
  std::lock_guard<std::mutex> lock(test->cb_lock_);
  test->received_.push_back(static_cast<uint8_t *>(frame->data)[0]);
  test->cb_cond_.notify_all();
}

/** The callback thread of a new run starts from no frame, so it used to
 * deliver the previous run's last frame first. */
TEST_F(RestartTest, CallbackDoesNotGetTheLastRunsFrame) {
  ASSERT_EQ(Start(Received), UVC_SUCCESS);
  SendFrame(0x10);
  {
    std::unique_lock<std::mutex> lock(cb_lock_);
    ASSERT_TRUE(cb_cond_.wait_for(lock, std::chrono::seconds(5),
                                  [this] { return received_.size() == 1; }));
  }
  Stop();

  ASSERT_EQ(Start(Received), UVC_SUCCESS);
  {
    /* Give the new callback thread time to deliver a frame it shouldn't. */
    std::unique_lock<std::mutex> lock(cb_lock_);
    EXPECT_FALSE(cb_cond_.wait_for(lock, std::chrono::milliseconds(200),
                                   [this] { return received_.size() > 1; }));
  }
  SendFrame(0x20);
  {
    std::unique_lock<std::mutex> lock(cb_lock_);
    ASSERT_TRUE(cb_cond_.wait_for(lock, std::chrono::seconds(5),
                                  [this] { return received_.size() >= 2; }));
  }
  Stop();
  EXPECT_EQ(received_, (std::vector<int>{0x10, 0x20}));
}

}  // namespace
