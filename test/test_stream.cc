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

#include <algorithm>
#include <cstring>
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
extern "C" void _uvc_process_payload(uvc_stream_handle_t *strmh,
                                     uint8_t *payload, size_t payload_len);
extern "C" void _uvc_populate_frame(uvc_stream_handle_t *strmh);
extern "C" void LIBUSB_CALL _uvc_stream_callback(struct libusb_transfer *transfer);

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

/** One isochronous packet: its status, and its payload if it arrived. */
struct Packet {
  libusb_transfer_status status;
  std::vector<uint8_t> payload;
};

/** Hand the stream callback a finished isochronous transfer. The stream isn't
 * running, so the callback frees the transfer instead of resubmitting it. */
void CompleteIso(uvc_stream_handle_t *strmh, const std::vector<Packet> &packets) {
  constexpr size_t kPacketBytes = 16;
  libusb_transfer *transfer = libusb_alloc_transfer(int(packets.size()));

  transfer->type = LIBUSB_TRANSFER_TYPE_ISOCHRONOUS;
  transfer->status = LIBUSB_TRANSFER_COMPLETED;
  transfer->user_data = strmh;
  transfer->num_iso_packets = int(packets.size());
  transfer->length = int(packets.size() * kPacketBytes);
  transfer->buffer = static_cast<unsigned char *>(calloc(packets.size(), kPacketBytes));
  libusb_set_iso_packet_lengths(transfer, kPacketBytes);
  for (size_t i = 0; i < packets.size(); ++i) {
    transfer->iso_packet_desc[i].status = packets[i].status;
    transfer->iso_packet_desc[i].actual_length = unsigned(packets[i].payload.size());
    std::copy(packets[i].payload.begin(), packets[i].payload.end(),
              transfer->buffer + i * kPacketBytes);
  }

  strmh->transfers[0] = transfer;
  _uvc_stream_callback(transfer);
}

/** Hand the stream callback a bulk transfer that failed. */
void FailBulk(uvc_stream_handle_t *strmh, libusb_transfer_status status,
              int actual_length) {
  libusb_transfer *transfer = libusb_alloc_transfer(0);

  transfer->type = LIBUSB_TRANSFER_TYPE_BULK;
  transfer->status = status;
  transfer->user_data = strmh;
  transfer->length = 16;
  transfer->actual_length = actual_length;
  transfer->buffer = static_cast<unsigned char *>(calloc(1, 16));

  strmh->transfers[0] = transfer;
  _uvc_stream_callback(transfer);
}

/** The picture last published, or nothing. */
std::vector<uint8_t> Published(const uvc_stream_handle_t *strmh) {
  return {strmh->holdbuf, strmh->holdbuf + strmh->hold_bytes};
}

using Bytes = std::vector<uint8_t>;
constexpr uint8_t kFid = UVC_STREAM_FID;
constexpr uint8_t kEof = UVC_STREAM_EOF;

/* A packet that failed left a hole in the picture, which was published all
 * the same (libuvc/libuvc#212). The last good picture has to stay. */
TEST(DamagedPicture, FailedIsoPacketDropsThePicture) {
  StreamFixture f;

  CompleteIso(f.handle(), {{LIBUSB_TRANSFER_COMPLETED, {0x02, kEof, 0x11}},
                           {LIBUSB_TRANSFER_COMPLETED, {0x02, kFid, 0x21}},
                           {LIBUSB_TRANSFER_ERROR, {}},
                           {LIBUSB_TRANSFER_COMPLETED, {0x02, uint8_t(kFid | kEof), 0x23}}});
  EXPECT_EQ(Published(f.handle()), Bytes({0x11}));

  /* And the next one is fine, with a gap in the sequence numbers. */
  uint32_t seq = f.handle()->hold_seq;
  CompleteIso(f.handle(), {{LIBUSB_TRANSFER_COMPLETED, {0x02, kEof, 0x31}}});
  EXPECT_EQ(Published(f.handle()), Bytes({0x31}));
  EXPECT_EQ(f.handle()->hold_seq, seq + 2);
}

/* With the end of one picture lost, the next header may already be the second
 * of the next picture: neither is known to be whole. */
TEST(DamagedPicture, LossBetweenPicturesDropsBoth) {
  StreamFixture f;

  CompleteIso(f.handle(), {{LIBUSB_TRANSFER_COMPLETED, {0x02, 0x00, 0x11}},
                           {LIBUSB_TRANSFER_ERROR, {}},
                           {LIBUSB_TRANSFER_COMPLETED, {0x02, uint8_t(kFid | kEof), 0x22}}});
  EXPECT_EQ(Published(f.handle()), Bytes());

  f.Process({0x02, kEof, 0x31});
  EXPECT_EQ(Published(f.handle()), Bytes({0x31}));
}

/** The error bit names the picture it is about, so only that one is dropped. */
TEST(DamagedPicture, ErrorBitDropsThePicture) {
  StreamFixture f;

  f.Process({0x02, 0x00, 0x11});
  f.Process({0x02, uint8_t(UVC_STREAM_ERR | kEof), 0x12});
  f.Process({0x02, kFid, 0x21});
  EXPECT_EQ(Published(f.handle()), Bytes());

  f.Process({0x02, uint8_t(kFid | kEof), 0x22});
  EXPECT_EQ(Published(f.handle()), Bytes({0x21, 0x22}));
}

/** A payload whose header can't be right is missing from the picture too. */
TEST(DamagedPicture, BogusHeaderDropsThePicture) {
  for (const Bytes &bogus : {Bytes{0xff, 0x00, 0x12}, Bytes{0x02, UVC_STREAM_PTS},
                             Bytes{0x02, UVC_STREAM_SCR}}) {
    StreamFixture f;

    f.Process({0x02, 0x00, 0x11});
    f.Process(bogus);
    f.Process({0x02, kEof, 0x13});
    EXPECT_EQ(Published(f.handle()), Bytes()) << "header " << int(bogus[0]) << " "
                                              << int(bogus[1]);
  }
}

TEST(DamagedPicture, FailedBulkTransferDropsThePicture) {
  StreamFixture f;

  f.Process({0x02, 0x00, 0x11});
  FailBulk(f.handle(), LIBUSB_TRANSFER_OVERFLOW, 0);
  f.Process({0x02, kEof, 0x13});
  EXPECT_EQ(Published(f.handle()), Bytes());
}

/** A camera that waits for a trigger lets its transfers time out, empty. */
TEST(DamagedPicture, EmptyBulkTimeoutLosesNothing) {
  StreamFixture f;

  FailBulk(f.handle(), LIBUSB_TRANSFER_TIMED_OUT, 0);
  f.Process({0x02, kEof, 0x11});
  EXPECT_EQ(Published(f.handle()), Bytes({0x11}));
}

/** Stopped in the middle of a picture, a stream starts afresh. */
TEST(DamagedPicture, StopForgetsThePictureInProgress) {
  StreamFixture f;

  f.Process({0x02, 0x00, 0x11});
  f.handle()->running = 1;
  EXPECT_EQ(uvc_stream_stop(f.handle()), UVC_SUCCESS);

  f.Process({0x02, kEof, 0x21});
  EXPECT_EQ(Published(f.handle()), Bytes({0x21}));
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

}  // namespace

TEST(FrameFormatForGuid, Gray8MatchesY800AndY8) {
  uint8_t y800[16] = {'Y', '8', '0', '0', 0x00, 0x00, 0x10, 0x00,
                      0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
  uint8_t y8[16] = {'Y', '8', ' ', ' ', 0x00, 0x00, 0x10, 0x00,
                    0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
  EXPECT_EQ(UVC_FRAME_FORMAT_GRAY8, uvc_frame_format_for_guid(y800));
  EXPECT_EQ(UVC_FRAME_FORMAT_GRAY8, uvc_frame_format_for_guid(y8));
}
