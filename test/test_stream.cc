/** @file test_stream.cc
 * @brief Tests for the payload header parser in src/stream.c.
 *
 * _uvc_process_payload() runs on every USB packet of every frame, and the
 * header it reads is entirely device-supplied: a length, a flags byte, and
 * optional PTS and SCR fields whose presence the flags announce.
 *
 * Nothing here needs USB. The function reads a few fields from the stream
 * handle and calls _uvc_swap_buffers() on end-of-frame, which only swaps
 * pointers under a mutex, so a hand-built handle is enough.
 */
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <vector>

#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

/* Echo the probe request except for fields overridden by the test. */
static unsigned char probe_request[48];
static uvc_stream_ctrl_t probe_reply;
static int claim_result, claims, transfers;

extern "C" int LIBUSB_CALL libusb_detach_kernel_driver(libusb_device_handle *,
                                                       int) {
  return LIBUSB_ERROR_NOT_FOUND;
}

extern "C" int LIBUSB_CALL libusb_claim_interface(libusb_device_handle *, int) {
  ++claims;
  return claim_result;
}

extern "C" int LIBUSB_CALL libusb_control_transfer(
    libusb_device_handle *, uint8_t, uint8_t request, uint16_t, uint16_t,
    unsigned char *data, uint16_t length, unsigned int) {
  ++transfers;
  if (request == UVC_SET_CUR)
    std::memcpy(probe_request, data, length);
  else if (request == UVC_GET_CUR) {
    std::memcpy(data, probe_request, length);
    if (probe_reply.bFormatIndex)
      data[2] = probe_reply.bFormatIndex;
    if (probe_reply.bFrameIndex)
      data[3] = probe_reply.bFrameIndex;
    if (probe_reply.dwFrameInterval) {
      INT_TO_DW(probe_reply.dwFrameInterval, data + 4);
    }
  } else  /* GET_MAX */
    std::memset(data, 0xff, length);
  return length;
}

/** The transfers that were submitted and have not ended, how many can be, and
 * what to do when one more is refused, if anything */
static std::vector<libusb_transfer *> in_flight;
static size_t submit_limit;
static std::function<void()> on_refusal;

extern "C" int LIBUSB_CALL libusb_submit_transfer(libusb_transfer *transfer) {
  if (in_flight.size() < submit_limit) {
    in_flight.push_back(transfer);
    return LIBUSB_SUCCESS;
  }
  if (on_refusal)
    on_refusal();
  return LIBUSB_ERROR_NO_DEVICE;
}

/** Told when a stop starts to cancel the transfers, if set */
static std::promise<void> *cancel_seen;

extern "C" int LIBUSB_CALL libusb_cancel_transfer(libusb_transfer *) {
  if (cancel_seen)
    cancel_seen->set_value();
  cancel_seen = nullptr;
  return LIBUSB_SUCCESS;
}

extern "C" int LIBUSB_CALL libusb_clear_halt(libusb_device_handle *,
                                             unsigned char) {
  return LIBUSB_SUCCESS;
}

extern "C" void _uvc_process_payload(uvc_stream_handle_t *strmh,
                                     uint8_t *payload, size_t payload_len);
extern "C" void _uvc_populate_frame(uvc_stream_handle_t *strmh);

namespace {

constexpr size_t kFrameBytes = 4096;

/** A stream handle with just enough set up to run the payload parser. */
class StreamFixture {
 public:
  StreamFixture(int is_isight = 0) {
    std::memset(&devh_, 0, sizeof(devh_));
    devh_.is_isight = is_isight;

    std::memset(&strmh_, 0, sizeof(strmh_));
    strmh_.devh = &devh_;
    strmh_.cur_ctrl.dwMaxVideoFrameSize = kFrameBytes;
    outbuf_.resize(kFrameBytes);
    holdbuf_.resize(kFrameBytes);
    meta_outbuf_.resize(LIBUVC_XFER_META_BUF_SIZE);
    meta_holdbuf_.resize(LIBUVC_XFER_META_BUF_SIZE);
    strmh_.outbuf = outbuf_.data();
    strmh_.holdbuf = holdbuf_.data();
    strmh_.meta_outbuf = meta_outbuf_.data();
    strmh_.meta_holdbuf = meta_holdbuf_.data();

    pthread_mutex_init(&strmh_.cb_mutex, nullptr);
    pthread_cond_init(&strmh_.cb_cond, nullptr);
  }

  ~StreamFixture() {
    pthread_cond_destroy(&strmh_.cb_cond);
    pthread_mutex_destroy(&strmh_.cb_mutex);
  }

  /** Feed a payload, copied to an exact-sized buffer so an overread lands
   * in a redzone rather than in adjacent test data. */
  void Process(const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> exact(payload);
    _uvc_process_payload(&strmh_, exact.data(), exact.size());
  }

  uvc_stream_handle_t *handle() { return &strmh_; }

 private:
  uvc_device_handle_t devh_;
  uvc_stream_handle_t strmh_;
  std::vector<uint8_t> outbuf_, holdbuf_, meta_outbuf_, meta_holdbuf_;
};

/* ABS_FMT entries (ANY, UNCOMPRESSED, COMPRESSED) are groups, not real
 * formats, and their GUID is all zeros. They used to be flagged as concrete
 * formats, so a format descriptor with an all-zero GUID matched them all and
 * uvc_get_stream_ctrl_format_size() went on to claim the interface and
 * negotiate it. No match means it returns before any USB traffic, so a
 * hand-built handle is enough. */
TEST(FrameFormatMatch, NullGuidDoesNotMatchAbstractFormats) {
  uint32_t intervals[] = {333333, 0};
  uvc_frame_desc_t frame;
  std::memset(&frame, 0, sizeof(frame));
  frame.prev = &frame;
  frame.wWidth = 640;
  frame.wHeight = 480;
  frame.intervals = intervals;

  uvc_format_desc_t format;
  std::memset(&format, 0, sizeof(format));
  format.prev = &format;
  format.bDescriptorSubtype = UVC_VS_FORMAT_UNCOMPRESSED;
  format.frame_descs = &frame;
  frame.parent = &format;

  uvc_streaming_interface_t stream_if;
  std::memset(&stream_if, 0, sizeof(stream_if));
  stream_if.prev = &stream_if;
  stream_if.format_descs = &format;
  format.parent = &stream_if;

  uvc_device_info_t info;
  std::memset(&info, 0, sizeof(info));
  info.stream_ifs = &stream_if;

  uvc_device_handle_t devh;
  std::memset(&devh, 0, sizeof(devh));
  devh.info = &info;

  for (enum uvc_frame_format cf :
       {UVC_FRAME_FORMAT_ANY, UVC_FRAME_FORMAT_UNCOMPRESSED,
        UVC_FRAME_FORMAT_COMPRESSED}) {
    uvc_stream_ctrl_t ctrl;
    EXPECT_EQ(UVC_ERROR_INVALID_MODE,
              uvc_get_stream_ctrl_format_size(&devh, &ctrl, cf, 640, 480, 0))
        << "format " << cf;
  }
}

/** A device with two 1920x1080 YUYV frame descriptors: one lists 24 Hz and
 * 24/1.001 Hz (libuvc/libuvc#297), the other has a range. */
class FrameIntervalTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static const uint8_t yuyv[16] = {'Y', 'U', 'Y', '2', 0x00, 0x00, 0x10, 0x00,
                                     0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b,
                                     0x71};

    claims = transfers = 0;
    probe_reply = {};
    claim_result = LIBUSB_SUCCESS;
    listed_.bFrameIndex = 1;
    listed_.prev = &range_;
    listed_.next = &range_;
    listed_.wWidth = 1920;
    listed_.wHeight = 1080;
    listed_.intervals = intervals_;
    listed_.dwDefaultFrameInterval = 416667;
    listed_.parent = &format_;

    range_.parent = &format_;
    range_.bFrameIndex = 2;
    range_.dwDefaultFrameInterval = 333666;
    range_.prev = &listed_;
    range_.wWidth = 1920;
    range_.wHeight = 1080;
    range_.dwMinFrameInterval = 133666;
    range_.dwMaxFrameInterval = 333666;
    range_.dwFrameIntervalStep = 100000;

    format_.bFormatIndex = 3;
    format_.prev = &format_;
    format_.parent = &stream_if_;
    std::memcpy(format_.guidFormat, yuyv, sizeof(yuyv));
    format_.frame_descs = &listed_;

    stream_if_.bInterfaceNumber = 4;
    stream_if_.prev = &stream_if_;
    stream_if_.format_descs = &format_;

    info_.stream_ifs = &stream_if_;
    devh_.info = &info_;
  }

  uvc_error_t Negotiate(const uvc_frame_desc_t *frame, uint32_t interval) {
    return uvc_get_stream_ctrl_frame_desc(&devh_, &ctrl_, frame, interval);
  }

  uvc_stream_ctrl_t ctrl_{};
  uint32_t intervals_[3] = {416667, 417083, 0};
  uvc_frame_desc_t listed_{}, range_{};
  uvc_format_desc_t format_{};
  uvc_streaming_interface_t stream_if_{};
  uvc_device_info_t info_{};
  uvc_device_handle_t devh_{};
};

TEST_F(FrameIntervalTest, ListedIntervalMatchesExactly) {
  EXPECT_EQ(Negotiate(&listed_, 416668), UVC_ERROR_INVALID_MODE);
  EXPECT_EQ(Negotiate(&listed_, 333666), UVC_ERROR_INVALID_MODE);
  EXPECT_EQ(Negotiate(&listed_, 400000), UVC_ERROR_INVALID_MODE);
  EXPECT_EQ(claims, 0);
  EXPECT_EQ(transfers, 0);
}

TEST_F(FrameIntervalTest, RangeMatchesItsSteps) {
  EXPECT_EQ(Negotiate(&range_, 133667), UVC_ERROR_INVALID_MODE);
  EXPECT_EQ(Negotiate(&range_, 133665), UVC_ERROR_INVALID_MODE);
  EXPECT_EQ(Negotiate(&range_, 433666), UVC_ERROR_INVALID_MODE);
  EXPECT_EQ(Negotiate(&range_, 200000), UVC_ERROR_INVALID_MODE);
  EXPECT_EQ(claims, 0);
  EXPECT_EQ(transfers, 0);
  EXPECT_EQ(Negotiate(&range_, 133666), UVC_SUCCESS);
  EXPECT_EQ(Negotiate(&range_, 233666), UVC_SUCCESS);
  EXPECT_EQ(Negotiate(&range_, 333666), UVC_SUCCESS);

  range_.dwFrameIntervalStep = 0;
  EXPECT_EQ(Negotiate(&range_, 133667), UVC_SUCCESS);
  EXPECT_EQ(ctrl_.dwFrameInterval, 133667u);
}

TEST_F(FrameIntervalTest, ZeroUsesTheSelectedDescriptorsDefault) {
  const auto *second = uvc_get_format_descs(&devh_)->frame_descs->next;
  ASSERT_EQ(Negotiate(second, 0), UVC_SUCCESS);
  EXPECT_EQ(ctrl_.bInterfaceNumber, 4);
  EXPECT_EQ(ctrl_.bFormatIndex, 3);
  EXPECT_EQ(ctrl_.bFrameIndex, 2);
  EXPECT_EQ(ctrl_.dwFrameInterval, 333666u);
  EXPECT_EQ(claims, 1);
  EXPECT_EQ(transfers, 3);
}

/** The camera is asked for the interval given, not for the default one. */
TEST_F(FrameIntervalTest, NegotiatesTheIntervalAskedFor) {
  /* 0 is the default, 416667 */
  const uint32_t asked_and_sent[][2] = {
      {417083, 417083}, {416667, 416667}, {0, 416667}};

  for (const auto &interval : asked_and_sent) {
    std::memset(probe_request, 0, sizeof(probe_request));
    EXPECT_EQ(Negotiate(&listed_, interval[0]), UVC_SUCCESS);
    EXPECT_EQ(DW_TO_UINT32(probe_request + 4), interval[1]);
    EXPECT_EQ(ctrl_.dwFrameInterval, interval[1]);
  }
}

TEST_F(FrameIntervalTest, ReturnsTheCamerasInterval) {
  probe_reply.dwFrameInterval = 417083;
  ASSERT_EQ(Negotiate(&listed_, 416667), UVC_SUCCESS);
  EXPECT_EQ(DW_TO_UINT32(probe_request + 4), 416667u);
  EXPECT_EQ(ctrl_.dwFrameInterval, 417083u);
}

TEST_F(FrameIntervalTest, RejectsChangedFormat) {
  probe_reply.bFormatIndex = 4;
  EXPECT_EQ(Negotiate(&listed_, 416667), UVC_ERROR_INVALID_MODE);
}

TEST_F(FrameIntervalTest, RejectsChangedFrame) {
  probe_reply.bFrameIndex = 2;
  EXPECT_EQ(Negotiate(&listed_, 416667), UVC_ERROR_INVALID_MODE);
}

TEST_F(FrameIntervalTest, NullFrameDoesNotTouchUsb) {
  EXPECT_EQ(Negotiate(nullptr, 0), UVC_ERROR_INVALID_PARAM);
  EXPECT_EQ(claims, 0);
  EXPECT_EQ(transfers, 0);
}

TEST_F(FrameIntervalTest, ClaimFailureStopsDescriptorNegotiation) {
  claim_result = LIBUSB_ERROR_BUSY;
  EXPECT_EQ(Negotiate(&listed_, 0), UVC_ERROR_BUSY);
  EXPECT_EQ(claims, 1);
  EXPECT_EQ(transfers, 0);
}

TEST_F(FrameIntervalTest, LegacyNoMatchDoesNotTouchUsb) {
  EXPECT_EQ(uvc_get_stream_ctrl_format_size(&devh_, &ctrl_,
                UVC_FRAME_FORMAT_YUYV, 1920, 720, 0), UVC_ERROR_INVALID_MODE);
  EXPECT_EQ(uvc_get_stream_ctrl_format_size(&devh_, &ctrl_,
                UVC_FRAME_FORMAT_YUYV, 1920, 1080, 10), UVC_ERROR_INVALID_MODE);
  EXPECT_EQ(claims, 0);
  EXPECT_EQ(transfers, 0);
}

TEST_F(FrameIntervalTest, ClaimFailureStopsLegacyNegotiation) {
  claim_result = LIBUSB_ERROR_BUSY;
  EXPECT_EQ(uvc_get_stream_ctrl_format_size(&devh_, &ctrl_,
                UVC_FRAME_FORMAT_YUYV, 1920, 1080, 0), UVC_ERROR_BUSY);
  EXPECT_EQ(claims, 1);
  EXPECT_EQ(transfers, 0);
  EXPECT_EQ(ctrl_.dwFrameInterval, 0u);
}

TEST_F(FrameIntervalTest, LegacyZeroUsesFirstListedInterval) {
  EXPECT_EQ(uvc_get_stream_ctrl_format_size(&devh_, &ctrl_,
                UVC_FRAME_FORMAT_YUYV, 1920, 1080, 0), UVC_SUCCESS);
  EXPECT_EQ(claims, 1);
  EXPECT_EQ(transfers, 3);
  EXPECT_EQ(ctrl_.dwFrameInterval, 416667u);
}

TEST_F(FrameIntervalTest, LegacyProbesOnlyTheMatchingRange) {
  range_.dwFrameIntervalStep = 0;
  EXPECT_EQ(uvc_get_stream_ctrl_format_size(&devh_, &ctrl_,
                UVC_FRAME_FORMAT_YUYV, 1920, 1080, 30), UVC_SUCCESS);
  EXPECT_EQ(transfers, 3);
  EXPECT_EQ(ctrl_.bFrameIndex, 2);
  EXPECT_EQ(ctrl_.dwFrameInterval, 333333u);
}

/* The PTS and SCR flags announce fields that follow the two-byte header, but
 * setting a flag does not make the bytes exist: bLength has to cover them.
 * The parser checked header_len against payload_len and then read the fields
 * regardless, so a two-byte packet with either flag set read past the end.
 * Found by fuzz_payload within seconds. */
TEST(PayloadHeader, PtsFlagOnShortHeaderIsRejected) {
  StreamFixture f;
  /* bLength=2, bmHeaderInfo=PTS. No room for the 4-byte PTS. */
  f.Process({0x02, UVC_STREAM_PTS});
  EXPECT_EQ(f.handle()->pts, 0u);
}

TEST(PayloadHeader, ScrFlagOnShortHeaderIsRejected) {
  StreamFixture f;
  /* bLength=2, bmHeaderInfo=SCR. No room for the 6-byte SCR. */
  f.Process({0x02, UVC_STREAM_SCR});
  EXPECT_EQ(f.handle()->last_scr, 0u);
}

TEST(PayloadHeader, PtsAndScrTogetherOnShortHeaderAreRejected) {
  StreamFixture f;
  f.Process({0x02, uint8_t(UVC_STREAM_PTS | UVC_STREAM_SCR)});
  EXPECT_EQ(f.handle()->pts, 0u);
  EXPECT_EQ(f.handle()->last_scr, 0u);
}

/** A header that does declare room for PTS is parsed. */
TEST(PayloadHeader, WellFormedPtsIsAccepted) {
  StreamFixture f;
  /* bLength=6: two header bytes plus a 4-byte PTS of 0x04030201. */
  f.Process({0x06, UVC_STREAM_PTS, 0x01, 0x02, 0x03, 0x04});
  EXPECT_EQ(f.handle()->pts, 0x04030201u);
}

/** And one declaring both fields. */
TEST(PayloadHeader, WellFormedPtsAndScrAreAccepted) {
  StreamFixture f;
  /* bLength=12: 2 + 4 (PTS) + 6 (SCR). */
  f.Process({0x0c, uint8_t(UVC_STREAM_PTS | UVC_STREAM_SCR),
             0x01, 0x02, 0x03, 0x04,
             0x05, 0x06, 0x07, 0x08, 0x09, 0x0a});
  EXPECT_EQ(f.handle()->pts, 0x04030201u);
  EXPECT_EQ(f.handle()->last_scr, 0x08070605u);
}

/** A header longer than the packet is refused outright. */
TEST(PayloadHeader, HeaderLongerThanPayloadIsRejected) {
  StreamFixture f;
  f.Process({0xff, 0x00, 0x00, 0x00});
  EXPECT_EQ(f.handle()->got_bytes, 0u);
}

/** The error bit means the packet is to be dropped, not parsed. */
TEST(PayloadHeader, ErrorBitDropsThePacket) {
  StreamFixture f;
  f.Process({0x02, UVC_STREAM_ERR, 0xaa, 0xbb, 0xcc});
  EXPECT_EQ(f.handle()->got_bytes, 0u);
}

/** An empty transfer is ignored rather than dereferenced. */
TEST(PayloadHeader, EmptyPayloadIsIgnored) {
  StreamFixture f;
  f.Process({});
  EXPECT_EQ(f.handle()->got_bytes, 0u);
}

/** Image data is copied out and counted. */
TEST(PayloadHeader, ImageDataIsAccumulated) {
  StreamFixture f;
  f.Process({0x02, 0x00, 0x11, 0x22, 0x33, 0x44});
  EXPECT_EQ(f.handle()->got_bytes, 4u);
}

/* got_bytes is clamped against dwMaxVideoFrameSize, but the clamp subtracted
 * the other way round, which underflows once the frame is exactly full --
 * both operands are size_t. Feed a full frame, then more. */
TEST(PayloadHeader, DataBeyondFrameSizeDoesNotUnderflowTheClamp) {
  StreamFixture f;

  std::vector<uint8_t> full{0x02, 0x00};
  full.resize(2 + kFrameBytes, 0x5a);
  f.Process(full);

  /* The frame is now full or has been published; either way another packet
     must not compute a negative amount of space left. */
  f.Process({0x02, 0x00, 0x11, 0x22, 0x33, 0x44});
  EXPECT_LE(f.handle()->got_bytes, kFrameBytes);
}

/* Metadata is clamped the same way and had the same underflow. */
TEST(PayloadHeader, MetadataBeyondBufferDoesNotUnderflowTheClamp) {
  StreamFixture f;

  /* bLength claims a long header, all of it metadata past the 2-byte
     prefix. Repeat until the metadata buffer is well past full. */
  std::vector<uint8_t> packet{0xff, 0x00};
  packet.resize(0xff, 0x5a);

  for (int i = 0; i < (LIBUVC_XFER_META_BUF_SIZE / 0xff) + 4; ++i)
    f.Process(packet);

  EXPECT_LE(f.handle()->meta_got_bytes, size_t(LIBUVC_XFER_META_BUF_SIZE));
}

/** The iSight quirk takes a different path through the same header logic. */
TEST(PayloadHeader, IsightShortPayloadIsSafe) {
  StreamFixture f(/*is_isight=*/1);
  f.Process({0x02, UVC_STREAM_SCR});
  f.Process({0x02, uint8_t(UVC_STREAM_PTS | UVC_STREAM_SCR)});
  EXPECT_LE(f.handle()->got_bytes, kFrameBytes);
}

/* uvc_frame_t documents source as the device that produced the image, so
 * one callback serving several cameras can tell their frames apart, but
 * nothing ever set it: callbacks always saw NULL (libuvc/libuvc#268). */
TEST(PopulateFrame, SourceIsTheDeviceHandle) {
  StreamFixture f;
  uvc_stream_handle_t *strmh = f.handle();

  uvc_frame_desc_t frame_desc{};
  frame_desc.bFrameIndex = 1;
  frame_desc.wWidth = 4;
  frame_desc.wHeight = 2;
  uvc_format_desc_t format_desc{};
  format_desc.bFormatIndex = 1;
  format_desc.frame_descs = &frame_desc;
  uvc_streaming_interface_t stream_if{};
  stream_if.format_descs = &format_desc;

  strmh->stream_if = &stream_if;
  strmh->cur_ctrl.bFormatIndex = 1;
  strmh->cur_ctrl.bFrameIndex = 1;
  strmh->frame_format = UVC_FRAME_FORMAT_YUYV;
  strmh->hold_bytes = 16;

  _uvc_populate_frame(strmh);

  EXPECT_EQ(strmh->frame.source, strmh->devh);
  EXPECT_NE(strmh->frame.source, nullptr);
  EXPECT_EQ(strmh->frame.width, 4u);
  free(strmh->frame.data);
}

/* A poll looked whether the stream was running before it took the lock. If it
 * then got the lock only after uvc_stream_stop(), nothing woke it any more. The
 * time limit can't make this test fail, only miss a missing lock. */
TEST(StreamPoll, SeesAStopWhileWaitingForTheLock) {
  StreamFixture f;
  uvc_stream_handle_t *strmh = f.handle();
  uvc_frame_t *frame = nullptr;
  strmh->running = 1;

  pthread_mutex_lock(&strmh->cb_mutex);
  auto poll = std::async(std::launch::async, uvc_stream_get_frame, strmh,
                         &frame, -1);
  EXPECT_EQ(poll.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);
  strmh->running = 0;
  pthread_mutex_unlock(&strmh->cb_mutex);

  EXPECT_EQ(poll.get(), UVC_ERROR_INVALID_PARAM);
}

/** What a callback was called with */
struct Calls {
  int frames = 0, losses = 0;
  std::promise<void> lost;

  static void Count(uvc_frame_t *frame, void *user_ptr) {
    auto *calls = static_cast<Calls *>(user_ptr);
    if (frame)
      ++calls->frames;
    else if (++calls->losses == 1)
      calls->lost.set_value();
  }
};

/** A camera with a bulk stream, opened with the real functions. Its transfers
 * only end when a test ends them, as libusb's event thread would. */
class StreamEndTest : public ::testing::Test {
 protected:
  StreamEndTest() {
    ctx_.num_transfer_bufs = LIBUVC_NUM_TRANSFER_BUFS;  /* as uvc_init() */
  }

  void SetUp() override {
    static const uint8_t yuyv[16] = {'Y', 'U', 'Y', '2', 0x00, 0x00, 0x10, 0x00,
                                     0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b,
                                     0x71};
    claim_result = LIBUSB_SUCCESS;
    in_flight.clear();
    submit_limit = SIZE_MAX;
    on_refusal = nullptr;

    frame_.bFrameIndex = 1;
    frame_.wWidth = 4;
    frame_.wHeight = 2;
    frame_.parent = &format_;
    format_.bFormatIndex = 1;
    std::memcpy(format_.guidFormat, yuyv, sizeof(yuyv));
    format_.frame_descs = &frame_;
    format_.parent = &stream_if_;
    stream_if_.format_descs = &format_;

    /* A single altsetting makes it a bulk stream. */
    interface_.altsetting = &altsetting_;
    interface_.num_altsetting = 1;
    config_.interface = &interface_;
    config_.bNumInterfaces = 1;
    info_.config = &config_;
    info_.stream_ifs = &stream_if_;
    dev_.ctx = &ctx_;
    devh_.dev = &dev_;
    devh_.info = &info_;

    uvc_stream_ctrl_t ctrl{};
    ctrl.bFormatIndex = 1;
    ctrl.bFrameIndex = 1;
    ctrl.dwMaxVideoFrameSize = 16;
    ctrl.dwMaxPayloadTransferSize = 64;
    ASSERT_EQ(uvc_stream_open_ctrl(&devh_, &strmh_, &ctrl), UVC_SUCCESS);
    devh_.claimed = 0;  /* so that libusb isn't asked to release it */
  }

  void TearDown() override {
    if (strmh_->running)
      Stop();
    uvc_stream_close(strmh_);
  }

  /** End every transfer. The stream may submit them again. */
  static void EndTransfers(libusb_transfer_status status) {
    std::vector<libusb_transfer *> ended;
    ended.swap(in_flight);
    for (auto *transfer : ended) {
      transfer->status = status;
      transfer->callback(transfer);
    }
  }

  uvc_error_t Stop() {
    std::promise<void> cancelled;
    cancel_seen = &cancelled;
    auto stop = std::async(std::launch::async, uvc_stream_stop, strmh_);
    if (!in_flight.empty()) {
      cancelled.get_future().wait();
      EndTransfers(LIBUSB_TRANSFER_CANCELLED);
    }
    uvc_error_t ret = stop.get();
    cancel_seen = nullptr;
    return ret;
  }

  void ReceiveFrame() {
    uint8_t payload[] = {0x02, UVC_STREAM_EOF, 0x11};
    _uvc_process_payload(strmh_, payload, sizeof(payload));
  }

  /** Poll without waiting. */
  uvc_error_t Poll() { return uvc_stream_get_frame(strmh_, &polled_, -1); }

  uvc_frame_desc_t frame_{};
  uvc_format_desc_t format_{};
  uvc_streaming_interface_t stream_if_{};
  libusb_interface_descriptor altsetting_{};
  libusb_interface interface_{};
  libusb_config_descriptor config_{};
  uvc_device_info_t info_{};
  uvc_context_t ctx_{};
  uvc_device_t dev_{};
  uvc_device_handle_t devh_{};
  uvc_stream_handle_t *strmh_ = nullptr;
  uvc_frame_t *polled_ = nullptr;
};

/* When a camera is unplugged, all its transfers end and no frame can follow.
 * Polling kept returning success without a frame, or waiting for one
 * (libuvc/libuvc#141). The frame that came before that is still returned. */
TEST_F(StreamEndTest, PollReturnsTheLastFrameThenTheLoss) {
  ASSERT_EQ(uvc_stream_start(strmh_, nullptr, nullptr, 0), UVC_SUCCESS);
  EXPECT_EQ(Poll(), UVC_SUCCESS);
  EXPECT_EQ(polled_, nullptr);

  ReceiveFrame();
  EndTransfers(LIBUSB_TRANSFER_NO_DEVICE);

  EXPECT_EQ(Poll(), UVC_SUCCESS);
  EXPECT_NE(polled_, nullptr);
  EXPECT_EQ(Poll(), UVC_ERROR_IO);
  EXPECT_EQ(polled_, nullptr);
}

/** The time limit is only there so that a missing wake-up can't hang the test. */
TEST_F(StreamEndTest, LossEndsAPollThatWaits) {
  ASSERT_EQ(uvc_stream_start(strmh_, nullptr, nullptr, 0), UVC_SUCCESS);
  auto poll = std::async(std::launch::async, uvc_stream_get_frame, strmh_,
                         &polled_, 10 * 1000 * 1000);
  EXPECT_EQ(poll.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);

  EndTransfers(LIBUSB_TRANSFER_NO_DEVICE);
  EXPECT_EQ(poll.get(), UVC_ERROR_IO);
  EXPECT_EQ(polled_, nullptr);
}

/** A transfer can also end well, and then be refused when submitted again. */
TEST_F(StreamEndTest, RefusedTransfersAreALoss) {
  ASSERT_EQ(uvc_stream_start(strmh_, nullptr, nullptr, 0), UVC_SUCCESS);
  EndTransfers(LIBUSB_TRANSFER_COMPLETED);
  EXPECT_EQ(Poll(), UVC_SUCCESS);

  submit_limit = 1;
  EndTransfers(LIBUSB_TRANSFER_COMPLETED);
  EXPECT_EQ(Poll(), UVC_SUCCESS) << "one transfer is left";

  submit_limit = 0;
  EndTransfers(LIBUSB_TRANSFER_COMPLETED);
  EXPECT_EQ(Poll(), UVC_ERROR_IO);
}

/** The camera goes while uvc_stream_start() is still submitting transfers. */
TEST_F(StreamEndTest, LossDuringTheStart) {
  submit_limit = 3;
  on_refusal = [] { EndTransfers(LIBUSB_TRANSFER_NO_DEVICE); };

  ASSERT_EQ(uvc_stream_start(strmh_, nullptr, nullptr, 0), UVC_SUCCESS);
  EXPECT_EQ(Poll(), UVC_ERROR_IO);
}

TEST_F(StreamEndTest, StreamCanBeStartedAgainAfterALoss) {
  ASSERT_EQ(uvc_stream_start(strmh_, nullptr, nullptr, 0), UVC_SUCCESS);
  EndTransfers(LIBUSB_TRANSFER_NO_DEVICE);
  EXPECT_EQ(Poll(), UVC_ERROR_IO);
  EXPECT_EQ(Stop(), UVC_SUCCESS);
  EXPECT_EQ(Poll(), UVC_ERROR_INVALID_PARAM);

  ASSERT_EQ(uvc_stream_start(strmh_, nullptr, nullptr, 0), UVC_SUCCESS);
  EXPECT_EQ(Poll(), UVC_SUCCESS);
}

/** With the flag, a callback gets the last frame and then NULL, once. */
TEST_F(StreamEndTest, CallbackGetsTheLastFrameThenTheLoss) {
  Calls calls;
  ASSERT_EQ(uvc_stream_start(strmh_, Calls::Count, &calls,
                             UVC_STREAM_NOTIFY_LOSS), UVC_SUCCESS);
  ReceiveFrame();
  EndTransfers(LIBUSB_TRANSFER_NO_DEVICE);

  EXPECT_EQ(calls.lost.get_future().wait_for(std::chrono::seconds(10)),
            std::future_status::ready);
  EXPECT_EQ(Stop(), UVC_SUCCESS);
  EXPECT_EQ(calls.frames, 1);
  EXPECT_EQ(calls.losses, 1);
}

/** Existing callbacks don't expect NULL. */
TEST_F(StreamEndTest, CallbackIsNotToldWithoutTheFlag) {
  Calls calls;
  ASSERT_EQ(uvc_stream_start(strmh_, Calls::Count, &calls, 0), UVC_SUCCESS);
  EndTransfers(LIBUSB_TRANSFER_NO_DEVICE);
  EXPECT_EQ(Stop(), UVC_SUCCESS);
  EXPECT_EQ(calls.losses, 0);
}

/** A stop ends all transfers too, but the next run has nothing to report. */
TEST_F(StreamEndTest, StopIsNoLoss) {
  ASSERT_EQ(uvc_stream_start(strmh_, nullptr, nullptr, 0), UVC_SUCCESS);
  EXPECT_EQ(Stop(), UVC_SUCCESS);

  ASSERT_EQ(uvc_stream_start(strmh_, nullptr, nullptr, 0), UVC_SUCCESS);
  EXPECT_EQ(Poll(), UVC_SUCCESS);
}

/** The error is returned, so the callback isn't told as well. */
TEST_F(StreamEndTest, FailedStartIsNoLoss) {
  Calls calls;
  submit_limit = 0;
  EXPECT_EQ(uvc_stream_start(strmh_, Calls::Count, &calls,
                             UVC_STREAM_NOTIFY_LOSS), UVC_ERROR_NO_DEVICE);
  EXPECT_EQ(calls.losses, 0);
}

/** The same with fewer and with more transfers than the default. A loop over
 * the default count would run past the end of the arrays, which a sanitizer
 * reports, or miss the last transfers. */
class StreamEndCountTest : public StreamEndTest,
                           public ::testing::WithParamInterface<int> {
 protected:
  void SetUp() override {
    ASSERT_EQ(uvc_set_num_transfer_bufs(&ctx_, GetParam()), UVC_SUCCESS);
    StreamEndTest::SetUp();
  }
};

TEST_P(StreamEndCountTest, LossIsReportedOnceEveryTransferHasEnded) {
  ASSERT_EQ(uvc_stream_start(strmh_, nullptr, nullptr, 0), UVC_SUCCESS);
  ASSERT_EQ(in_flight.size(), static_cast<size_t>(GetParam()));

  libusb_transfer *last = in_flight.back();
  in_flight.pop_back();
  EndTransfers(LIBUSB_TRANSFER_NO_DEVICE);
  EXPECT_EQ(Poll(), UVC_SUCCESS) << "one transfer is left";

  in_flight.push_back(last);
  EndTransfers(LIBUSB_TRANSFER_NO_DEVICE);
  EXPECT_EQ(Poll(), UVC_ERROR_IO);
}

/** The transfers that uvc_stream_start() could not submit don't count. */
TEST_P(StreamEndCountTest, LossAfterAPartialStart) {
  submit_limit = 2;
  ASSERT_EQ(uvc_stream_start(strmh_, nullptr, nullptr, 0), UVC_SUCCESS);
  EXPECT_EQ(Poll(), UVC_SUCCESS);

  EndTransfers(LIBUSB_TRANSFER_NO_DEVICE);
  EXPECT_EQ(Poll(), UVC_ERROR_IO);
}

INSTANTIATE_TEST_SUITE_P(FewerAndMore, StreamEndCountTest,
                         ::testing::Values(3, LIBUVC_NUM_TRANSFER_BUFS + 3),
                         ::testing::PrintToStringParamName());

}  // namespace

TEST(FrameFormatForGuid, Gray8MatchesY800AndY8) {
  uint8_t y800[16] = {'Y', '8', '0', '0', 0x00, 0x00, 0x10, 0x00,
                      0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
  uint8_t y8[16] = {'Y', '8', ' ', ' ', 0x00, 0x00, 0x10, 0x00,
                    0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
  EXPECT_EQ(UVC_FRAME_FORMAT_GRAY8, uvc_frame_format_for_guid(y800));
  EXPECT_EQ(UVC_FRAME_FORMAT_GRAY8, uvc_frame_format_for_guid(y8));
}

extern "C" size_t _uvc_endpoint_bytes_per_packet(
    const struct libusb_interface_descriptor *altsetting,
    uint8_t endpoint_address);

/** An endpoint descriptor, as libusb hands it over. */
static libusb_endpoint_descriptor Endpoint(uint8_t address, uint8_t type,
                                           uint16_t max_packet_size) {
  libusb_endpoint_descriptor endpoint{};
  endpoint.bLength = LIBUSB_DT_ENDPOINT_SIZE;
  endpoint.bDescriptorType = LIBUSB_DT_ENDPOINT;
  endpoint.bEndpointAddress = address;
  endpoint.bmAttributes = type;
  endpoint.wMaxPacketSize = max_packet_size;
  return endpoint;
}

/* A SuperSpeed altsetting can list the bulk endpoint for still images before
 * the video one. Its companion's wBytesPerInterval, 0 for bulk, was taken for
 * the video endpoint's, so the altsetting looked like it had no bandwidth. */
TEST(EndpointBytesPerPacket, SuperSpeedCompanionIsTheVideoEndpoints) {
  static unsigned char still_companion[] = {0x06, 0x30, 0x00, 0x00,
                                                  0x00, 0x00};
  /* bMaxBurst 2, wBytesPerInterval 3072 */
  static unsigned char video_companion[] = {0x06, 0x30, 0x02, 0x00,
                                                  0x00, 0x0c};
  libusb_endpoint_descriptor endpoints[] = {
      Endpoint(0x82, LIBUSB_TRANSFER_TYPE_BULK, 1024),
      Endpoint(0x81, LIBUSB_TRANSFER_TYPE_ISOCHRONOUS, 1024)};
  endpoints[0].extra = still_companion;
  endpoints[0].extra_length = sizeof(still_companion);
  endpoints[1].extra = video_companion;
  endpoints[1].extra_length = sizeof(video_companion);

  libusb_interface_descriptor altsetting{};
  altsetting.bNumEndpoints = 2;
  altsetting.endpoint = endpoints;

  EXPECT_EQ(_uvc_endpoint_bytes_per_packet(&altsetting, 0x81), 3072u);
}

/** Without a companion, wMaxPacketSize holds the size and the multiplier. */
TEST(EndpointBytesPerPacket, HighSpeedUsesMaxPacketSize) {
  libusb_endpoint_descriptor endpoints[] = {
      Endpoint(0x82, LIBUSB_TRANSFER_TYPE_BULK, 512),
      Endpoint(0x81, LIBUSB_TRANSFER_TYPE_ISOCHRONOUS, 0x1400)};

  libusb_interface_descriptor altsetting{};
  altsetting.bNumEndpoints = 2;
  altsetting.endpoint = endpoints;

  EXPECT_EQ(_uvc_endpoint_bytes_per_packet(&altsetting, 0x81), 3072u);
  EXPECT_EQ(_uvc_endpoint_bytes_per_packet(&altsetting, 0x83), 0u);
}
