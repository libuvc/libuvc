/** @file test_stream_ctrl.cc
 * @brief Tests for changing the settings of an open stream in src/stream.c.
 *
 * Nothing here needs USB. Committing the settings takes a single control
 * transfer, and this file defines the libusb function for that.
 */
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <future>
#include <vector>

#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

extern "C" void _uvc_process_payload(uvc_stream_handle_t *strmh,
                                     uint8_t *payload, size_t payload_len);

/** What the camera answers: 0 to accept the settings, or a libusb error */
static int commit_error;

/** Told when the camera was asked, if set */
static std::promise<void> *commit_seen;

extern "C" int LIBUSB_CALL libusb_control_transfer(
    libusb_device_handle *, uint8_t, uint8_t, uint16_t, uint16_t,
    unsigned char *, uint16_t length, unsigned int) {
  if (commit_seen)
    commit_seen->set_value();
  return commit_error ? commit_error : length;
}

namespace {

constexpr uint32_t kSmall = 16;
constexpr uint32_t kLarge = 64;

/** An open stream for pictures of up to kSmall bytes. */
class StreamCtrlTest : public ::testing::Test {
 protected:
  void SetUp() override {
    commit_error = 0;
    stream_if_.prev = &stream_if_;
    info_.stream_ifs = &stream_if_;
    ctx_.num_transfer_bufs = LIBUVC_NUM_TRANSFER_BUFS;  /* as uvc_init() */
    dev_.ctx = &ctx_;
    devh_.dev = &dev_;
    devh_.info = &info_;
    ASSERT_EQ(Open(), UVC_SUCCESS);
  }

  void TearDown() override {
    if (strmh_)
      Close();
  }

  uvc_error_t Open() {
    uvc_stream_ctrl_t ctrl{};
    ctrl.dwMaxVideoFrameSize = kSmall;
    devh_.claimed = 1;  /* interface 0, by the negotiation */
    return uvc_stream_open_ctrl(&devh_, &strmh_, &ctrl);
  }

  void Close() {
    devh_.claimed = 0;  /* so that libusb isn't asked to release it */
    uvc_stream_close(strmh_);
    strmh_ = nullptr;
  }

  uvc_error_t SetFrameSize(uint32_t bytes) {
    uvc_stream_ctrl_t ctrl = strmh_->cur_ctrl;
    ctrl.dwMaxVideoFrameSize = bytes;
    return uvc_stream_ctrl(strmh_, &ctrl);
  }

  void Receive(uint8_t flags, size_t bytes, uint8_t value) {
    std::vector<uint8_t> payload(2 + bytes, value);
    payload[0] = 2;
    payload[1] = flags;
    _uvc_process_payload(strmh_, payload.data(), payload.size());
  }

  std::vector<uint8_t> LastPicture() {
    return {strmh_->holdbuf, strmh_->holdbuf + strmh_->hold_bytes};
  }

  uvc_streaming_interface_t stream_if_{};
  uvc_context_t ctx_{};
  uvc_device_t dev_{};
  uvc_device_info_t info_{};
  uvc_device_handle_t devh_{};
  uvc_stream_handle_t *strmh_ = nullptr;
};

/** A sanitizer reports it if a buffer still has the old size. There are two,
 * which take turns. */
TEST_F(StreamCtrlTest, LargerPicturesFit) {
  ASSERT_EQ(SetFrameSize(kLarge), UVC_SUCCESS);

  for (uint8_t value : {1, 2}) {
    Receive(UVC_STREAM_EOF, kLarge, value);
    EXPECT_EQ(LastPicture(), std::vector<uint8_t>(kLarge, value));
  }
}

/** One finished picture, and one in progress */
TEST_F(StreamCtrlTest, ForgetsPicturesOfTheOldSize) {
  Receive(UVC_STREAM_EOF, kSmall, 1);
  Receive(0, kSmall - 1, 2);

  ASSERT_EQ(SetFrameSize(kSmall / 2), UVC_SUCCESS);
  EXPECT_EQ(strmh_->hold_seq, 0u);
  EXPECT_EQ(strmh_->hold_bytes, 0u);
  EXPECT_EQ(strmh_->got_bytes, 0u);
}

/** uvc_stream_get_frame() holds the lock while it copies a picture. On another
 * thread, it may still do that after the stream was stopped. The time limit
 * can't make this test fail, only miss a missing lock. */
TEST_F(StreamCtrlTest, WaitsForAPollerThatIsCopying) {
  std::promise<void> seen;
  Receive(UVC_STREAM_EOF, kSmall, 1);

  pthread_mutex_lock(&strmh_->cb_mutex);
  commit_seen = &seen;
  auto resize = std::async(std::launch::async,
                           [this] { return SetFrameSize(kLarge); });
  seen.get_future().wait();
  EXPECT_EQ(resize.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);
  EXPECT_EQ(LastPicture(), std::vector<uint8_t>(kSmall, 1));
  EXPECT_EQ(strmh_->cur_ctrl.dwMaxVideoFrameSize, kSmall);
  pthread_mutex_unlock(&strmh_->cb_mutex);

  EXPECT_EQ(resize.get(), UVC_SUCCESS);
  commit_seen = nullptr;
  EXPECT_EQ(strmh_->cur_ctrl.dwMaxVideoFrameSize, kLarge);
}

TEST_F(StreamCtrlTest, KeepsTheOldSizeIfTheCameraRefuses) {
  Receive(UVC_STREAM_EOF, kSmall, 1);
  commit_error = LIBUSB_ERROR_PIPE;

  EXPECT_EQ(SetFrameSize(kLarge), UVC_ERROR_PIPE);
  EXPECT_EQ(strmh_->cur_ctrl.dwMaxVideoFrameSize, kSmall);
  EXPECT_EQ(LastPicture(), std::vector<uint8_t>(kSmall, 1));

  Receive(UVC_STREAM_EOF, kLarge, 2);
  EXPECT_EQ(LastPicture(), std::vector<uint8_t>(kSmall, 2));
}

/** A sanitizer reports it if that leaks the buffers. */
TEST_F(StreamCtrlTest, OpenFailsIfTheCameraRefuses) {
  Close();
  commit_error = LIBUSB_ERROR_PIPE;

  EXPECT_EQ(Open(), UVC_ERROR_PIPE);
  EXPECT_EQ(devh_.streams, nullptr);
}

/** Every transfer slot starts empty; uvc_stream_stop() relies on it. A
 * sanitizer reports it if the arrays are shorter than the count. */
static void ExpectEmptySlots(uvc_stream_handle_t *strmh, int count) {
  ASSERT_EQ(strmh->num_transfer_bufs, count);
  ASSERT_NE(strmh->transfers, nullptr);
  ASSERT_NE(strmh->transfer_bufs, nullptr);
  for (int i = 0; i < count; ++i) {
    EXPECT_EQ(strmh->transfers[i], nullptr);
    EXPECT_EQ(strmh->transfer_bufs[i], nullptr);
  }
}

TEST_F(StreamCtrlTest, OpenTakesTheCompiledInTransferCount) {
  ExpectEmptySlots(strmh_, LIBUVC_NUM_TRANSFER_BUFS);
}

TEST_F(StreamCtrlTest, OpenTakesTheContextTransferCount) {
  Close();
  ASSERT_EQ(uvc_set_num_transfer_bufs(&ctx_, 3), UVC_SUCCESS);

  ASSERT_EQ(Open(), UVC_SUCCESS);
  ExpectEmptySlots(strmh_, 3);
}

TEST_F(StreamCtrlTest, ContextRejectsFewerThanOneTransfer) {
  EXPECT_EQ(uvc_set_num_transfer_bufs(&ctx_, 0), UVC_ERROR_INVALID_PARAM);
  EXPECT_EQ(uvc_set_num_transfer_bufs(&ctx_, -1), UVC_ERROR_INVALID_PARAM);
  EXPECT_EQ(ctx_.num_transfer_bufs, LIBUVC_NUM_TRANSFER_BUFS);
}

/** Changing the context leaves an open stream alone. */
TEST_F(StreamCtrlTest, OpenStreamKeepsItsTransferCount) {
  ASSERT_EQ(uvc_set_num_transfer_bufs(&ctx_, 3), UVC_SUCCESS);
  ExpectEmptySlots(strmh_, LIBUVC_NUM_TRANSFER_BUFS);
}

/** Smaller then larger: a sanitizer reports it if the old arrays leak or
 * the new ones are too short. */
TEST_F(StreamCtrlTest, StreamTransferCountCanChange) {
  ASSERT_EQ(uvc_stream_set_num_transfer_bufs(strmh_, 2), UVC_SUCCESS);
  ExpectEmptySlots(strmh_, 2);

  ASSERT_EQ(uvc_stream_set_num_transfer_bufs(strmh_, 7), UVC_SUCCESS);
  ExpectEmptySlots(strmh_, 7);
}

TEST_F(StreamCtrlTest, StreamRejectsFewerThanOneTransfer) {
  EXPECT_EQ(uvc_stream_set_num_transfer_bufs(strmh_, 0),
            UVC_ERROR_INVALID_PARAM);
  EXPECT_EQ(uvc_stream_set_num_transfer_bufs(strmh_, -1),
            UVC_ERROR_INVALID_PARAM);
  ExpectEmptySlots(strmh_, LIBUVC_NUM_TRANSFER_BUFS);
}

/** Its transfers are in flight, so the arrays must stay as they are. */
TEST_F(StreamCtrlTest, RunningStreamKeepsItsTransferCount) {
  strmh_->running = 1;
  EXPECT_EQ(uvc_stream_set_num_transfer_bufs(strmh_, 2), UVC_ERROR_BUSY);
  strmh_->running = 0;

  ExpectEmptySlots(strmh_, LIBUVC_NUM_TRANSFER_BUFS);
}

}  // namespace
