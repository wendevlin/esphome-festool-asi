#pragma once

// FMP framing and message coding for Festool CT dust extractors (docs/PROTOCOL.md, B.4/B.5).
//
// Plain C++ without ESP-IDF or ESPHome dependencies, so it can be unit tested on the host
// (tests/festool_ct/fmp_test.cpp). No heap allocation: every function works on caller buffers and
// checks all bounds. Port of the tested Python implementation (ha-festool-ct, api/protocol.py).
//
// A frame on the wire is COBS(0x02, route, protobuf..., crc_hi, crc_lo) + 0x00.

#include <cstddef>
#include <cstdint>

namespace esphome::festool_ct::fmp {

static constexpr uint8_t FRAME_START = 0x02;
static constexpr uint8_t ROUTE_APP_TO_MAIN = 0x41;
static constexpr uint8_t ROUTE_APP_TO_BLE = 0x21;
/// Write chunk size on 3734fe03 (ATT MTU 23 - 3).
static constexpr size_t MAX_CHUNK = 20;
/// Request ids are 1..MAX_REQ_ID.
static constexpr uint8_t MAX_REQ_ID = 127;

/// Largest COBS block (frame without the 0x00 delimiter) the stream decoder keeps. The CT's answers
/// are ~20 bytes; anything longer than this is garbage or a lost delimiter.
static constexpr size_t MAX_BLOCK = 256;
/// Large enough for every request this component builds (the biggest is ~22 bytes).
static constexpr size_t MAX_TX_FRAME = 64;

// Wire types
static constexpr uint8_t WIRE_VARINT = 0;
static constexpr uint8_t WIRE_I64 = 1;
static constexpr uint8_t WIRE_LEN = 2;
static constexpr uint8_t WIRE_I32 = 5;

// Top level fields of a frame
static constexpr uint32_t TOP_REQUEST = 3;
static constexpr uint32_t TOP_RESPONSE = 4;
static constexpr uint32_t TOP_EVENT = 5;

// Fields inside a request/response; field 1 is always the request id.
static constexpr uint32_t FIELD_REQ_ID = 1;
static constexpr uint32_t FIELD_STATE = 21;  ///< state query / handshake
static constexpr uint32_t FIELD_IDENTIFY = 42;
static constexpr uint32_t FIELD_CT_CONTROL = 62;

// Fields inside an unsolicited event
static constexpr uint32_t EVENT_CT_STATE = 7;

// Fields inside a CT state / CT control message
static constexpr uint32_t CT_POWER = 1;
static constexpr uint32_t CT_SUCTION = 4;
static constexpr uint32_t CT_ORIGIN = 6;
static constexpr uint32_t CT_SUCTION_PERCENT = 1;

static constexpr uint32_t ORIGIN_APP = 1;
static constexpr uint32_t IDENTIFY_SECONDS = 10;

static constexpr int SUCTION_MIN = 20;
static constexpr int SUCTION_MAX = 100;

/// Power value of the CT control message.
enum Power : uint8_t {
  POWER_ON = 1,
  POWER_AUTO = 2,  ///< seen by other implementations, meaning not verified (probably auto mode)
  POWER_OFF = 3,
};

// ---------------------------------------------------------------------------------------------
// Checksum and COBS

/// CRC-16 with the Modbus polynomial (reflected 0xA001) but init 0x0000.
uint16_t crc16(const uint8_t *data, size_t len);

/// COBS-encode (without the trailing zero). Returns the encoded length, 0 if `out` is too small.
size_t cobs_encode(const uint8_t *in, size_t len, uint8_t *out, size_t out_size);

/// Decode one COBS block (without the trailing zero). Returns false on a malformed block or if
/// `out` is too small; `out_len` is then undefined.
bool cobs_decode(const uint8_t *in, size_t len, uint8_t *out, size_t out_size, size_t &out_len);

// ---------------------------------------------------------------------------------------------
// Protobuf writer

class Writer {
 public:
  Writer(uint8_t *buf, size_t cap) : buf_(buf), cap_(cap) {}
  void byte(uint8_t b);
  void bytes(const uint8_t *data, size_t len);
  void varint(uint64_t value);
  void varint_field(uint32_t number, uint64_t value);
  void len_field(uint32_t number, const uint8_t *data, size_t len);
  size_t size() const { return this->len_; }
  /// True if anything did not fit; the content is then unusable.
  bool overflow() const { return this->overflow_; }
  bool ok() const { return !this->overflow_; }

 protected:
  uint8_t *buf_;
  size_t cap_;
  size_t len_{0};
  bool overflow_{false};
};

/// Number of bytes varint(value) takes.
size_t varint_size(uint64_t value);

// ---------------------------------------------------------------------------------------------
// Protobuf reader

struct Field {
  uint32_t number{0};
  uint8_t wire{0};
  uint64_t value{0};             ///< varint / fixed32 / fixed64 value
  const uint8_t *data{nullptr};  ///< length-delimited payload (points into the input)
  size_t len{0};
};

/// Iterates the fields of one message. Stops at the end or at the first malformed field (then
/// error() is true). Unknown wire types (3/4, groups) are errors, like in the Python reference.
class Reader {
 public:
  Reader(const uint8_t *data, size_t len) : data_(data), len_(len) {}
  bool next(Field &field);
  bool error() const { return this->error_; }

 protected:
  bool read_varint_(uint64_t &value);
  const uint8_t *data_;
  size_t len_;
  size_t pos_{0};
  bool error_{false};
};

// ---------------------------------------------------------------------------------------------
// Requests

/// Body of a CT control command. power: POWER_* or 0 to leave out; suction: 20..100 or 0 to leave
/// out. Returns the length, 0 on an invalid suction value or a too small buffer.
size_t ct_control_body(uint8_t power, int suction, uint8_t *out, size_t cap);

/// Body of an identify command (LED steady for IDENTIFY_SECONDS, or off).
size_t identify_body(bool enable, uint8_t *out, size_t cap);

/// Protobuf of a request: 1A <len> { 08 <req_id> <command_field> <len> <body> }. Returns 0 if it
/// does not fit.
size_t build_request(uint8_t req_id, uint32_t command_field, const uint8_t *body, size_t body_len, uint8_t *out,
                     size_t cap);

/// Complete frame, 0x00 delimiter included. Returns 0 if it does not fit.
size_t encode_frame(const uint8_t *proto, size_t proto_len, uint8_t route, uint8_t *out, size_t cap);

/// build_request() + encode_frame() in one step.
size_t encode_request_frame(uint8_t req_id, uint32_t command_field, const uint8_t *body, size_t body_len,
                            uint8_t *out, size_t cap, uint8_t route = ROUTE_APP_TO_MAIN);

/// Next request id after `req_id` (1..127, wraps to 1).
inline uint8_t next_req_id(uint8_t req_id) { return static_cast<uint8_t>(req_id % MAX_REQ_ID + 1); }

// ---------------------------------------------------------------------------------------------
// Frames, responses, events

enum class DecodeResult : uint8_t {
  OK,
  BAD_COBS,
  TOO_SHORT,
  BAD_CRC,
  BAD_START,
  BAD_PROTOBUF,
};
const char *decode_result_str(DecodeResult result);

struct Frame {
  uint8_t route{0};
  const uint8_t *proto{nullptr};  ///< points into the scratch buffer passed to decode_frame()
  size_t proto_len{0};
};

/// COBS-decode one block (delimiter already removed) into `scratch`, check the CRC and the start
/// byte.
DecodeResult decode_frame(const uint8_t *block, size_t len, uint8_t *scratch, size_t scratch_size, Frame &frame);

struct CTState {
  int16_t power{-1};    ///< -1 = unknown, else the raw power value (1 on, 2 auto?, 3 off)
  int16_t suction{-1};  ///< -1 = unknown, else 0..100 %

  bool has_power() const { return this->power >= 0; }
  bool has_suction() const { return this->suction >= 0; }
  bool empty() const { return !this->has_power() && !this->has_suction(); }
  /// Only POWER_ON counts as on (2 "auto" is shown as off).
  bool is_on() const { return this->power == POWER_ON; }
  /// This state updated with the known values of `other`.
  CTState merged(const CTState &other) const {
    CTState out = *this;
    if (other.has_power())
      out.power = other.power;
    if (other.has_suction())
      out.suction = other.suction;
    return out;
  }
  bool operator==(const CTState &o) const { return this->power == o.power && this->suction == o.suction; }
  bool operator!=(const CTState &o) const { return !(*this == o); }
};

/// Parse a CT state/control message ({1: power, 4: {1: suction}, 6: origin}). Suction values above
/// 100 are ignored. Returns false on malformed protobuf.
bool parse_ct_state(const uint8_t *data, size_t len, CTState &state);

struct Message {
  uint32_t kind{0};  ///< TOP_RESPONSE or TOP_EVENT
  uint8_t route{0};
  bool has_req_id{false};
  uint8_t req_id{0};
  bool has_state{false};
  /// The state came from a state query answer (field 21); such answers may predate the last
  /// control command (stale-state guard).
  bool state_from_query{false};
  CTState state;
};

static constexpr size_t MAX_MESSAGES = 4;

/// Decode the responses and events of a frame (requests and unknown top level fields are skipped).
/// Returns the number of messages written to `out` (at most `max`), or -1 on malformed protobuf.
int parse_messages(const Frame &frame, Message *out, size_t max);

/// Reassembles COBS blocks from a stream of notification chunks.
class FrameDecoder {
 public:
  /// Feed a chunk; calls `on_block(const uint8_t *block, size_t len)` for every complete block.
  template<typename F> void feed(const uint8_t *data, size_t len, F &&on_block) {
    for (size_t i = 0; i < len; i++) {
      const uint8_t b = data[i];
      if (b == 0) {
        if (this->len_ > 0 && !this->overflow_)
          on_block(static_cast<const uint8_t *>(this->buf_), this->len_);
        this->len_ = 0;
        this->overflow_ = false;
        continue;
      }
      if (this->overflow_)
        continue;
      if (this->len_ >= MAX_BLOCK) {
        // Garbage or a lost delimiter: drop everything up to the next zero.
        this->overflow_ = true;
        this->len_ = 0;
        continue;
      }
      this->buf_[this->len_++] = b;
    }
  }
  /// Drop a partially received frame.
  void reset() {
    this->len_ = 0;
    this->overflow_ = false;
  }
  size_t pending() const { return this->len_; }

 protected:
  uint8_t buf_[MAX_BLOCK];
  size_t len_{0};
  bool overflow_{false};
};

}  // namespace esphome::festool_ct::fmp
