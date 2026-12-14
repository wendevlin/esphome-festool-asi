// Host test for the FMP framing (components/festool_ct/fmp.*), using the frames verified on a
// CTLC SYS I (docs/PROTOCOL.md B.5) and the same vectors as the Python tests of ha-festool-ct
// (tests/api/test_protocol.py).
//
// Build and run from the repository root (CI does the same):
//   g++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -I components
//       components/festool_ct/fmp.cpp tests/festool_ct/fmp_test.cpp -o /tmp/fmp_test && /tmp/fmp_test

#include "festool_ct/fmp.h"

#include <cstdio>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

using namespace esphome::festool_ct::fmp;
using Bytes = std::vector<uint8_t>;

static int failures = 0;
static int checks = 0;

#define CHECK(cond) \
  do { \
    checks++; \
    if (!(cond)) { \
      failures++; \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
  } while (0)

static Bytes hex(const char *s) {
  Bytes out;
  int hi = -1;
  for (; *s != '\0'; s++) {
    int v;
    if (*s >= '0' && *s <= '9') {
      v = *s - '0';
    } else if (*s >= 'a' && *s <= 'f') {
      v = *s - 'a' + 10;
    } else if (*s >= 'A' && *s <= 'F') {
      v = *s - 'A' + 10;
    } else {
      continue;  // spaces and separators
    }
    if (hi < 0) {
      hi = v;
    } else {
      out.push_back(static_cast<uint8_t>(hi << 4 | v));
      hi = -1;
    }
  }
  return out;
}

static std::string to_hex(const Bytes &b) {
  std::string s;
  char buf[4];
  for (auto x : b) {
    std::snprintf(buf, sizeof(buf), "%02x", x);
    s += buf;
  }
  return s;
}

static Bytes cobs(const Bytes &raw) {
  Bytes out(raw.size() + raw.size() / 254 + 2);
  size_t n = cobs_encode(raw.data(), raw.size(), out.data(), out.size());
  out.resize(n);
  return out;
}

static Bytes request_frame(uint8_t req_id, uint32_t field, const Bytes &body) {
  Bytes out(MAX_TX_FRAME);
  size_t n = encode_request_frame(req_id, field, body.data(), body.size(), out.data(), out.size());
  out.resize(n);
  return out;
}

static Bytes control_body(uint8_t power, int suction) {
  Bytes out(16);
  out.resize(ct_control_body(power, suction, out.data(), out.size()));
  return out;
}

static Bytes identify(bool enable) {
  Bytes out(16);
  out.resize(identify_body(enable, out.data(), out.size()));
  return out;
}

struct Decoded {
  DecodeResult result{DecodeResult::BAD_COBS};
  uint8_t route{0};
  Bytes proto;
  int count{-2};
  Message messages[MAX_MESSAGES];
};

/// Decode one COBS block (without delimiter) and its messages.
static Decoded decode(const Bytes &block) {
  Decoded d;
  uint8_t scratch[MAX_BLOCK];
  Frame frame;
  d.result = decode_frame(block.data(), block.size(), scratch, sizeof(scratch), frame);
  if (d.result != DecodeResult::OK)
    return d;
  d.route = frame.route;
  d.proto.assign(frame.proto, frame.proto + frame.proto_len);
  d.count = parse_messages(frame, d.messages, MAX_MESSAGES);
  return d;
}

static Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const auto &p : parts)
    out.insert(out.end(), p.begin(), p.end());
  return out;
}

static Bytes varint_field(uint32_t number, uint64_t value) {
  Bytes out(16);
  Writer w(out.data(), out.size());
  w.varint_field(number, value);
  out.resize(w.size());
  return out;
}

static Bytes len_field(uint32_t number, const Bytes &value) {
  Bytes out(value.size() + 16);
  Writer w(out.data(), out.size());
  w.len_field(number, value.data(), value.size());
  out.resize(w.size());
  return out;
}

static Bytes proto_request(uint8_t req_id, uint32_t field) {
  Bytes out(MAX_TX_FRAME);
  out.resize(build_request(req_id, field, nullptr, 0, out.data(), out.size()));
  return out;
}

// --- tests -----------------------------------------------------------------------------------

static void test_encode_verified_frames() {
  CHECK(to_hex(request_frame(1, FIELD_STATE, {})) == "0902411a050801aa010385a600");
  CHECK(to_hex(request_frame(2, FIELD_IDENTIFY, identify(true))) == "1002411a090802d202040801100ad86400");
  CHECK(to_hex(request_frame(4, FIELD_CT_CONTROL, control_body(POWER_ON, 0))) ==
        "1002411a090804f20304080130" "01e69c00");
  CHECK(to_hex(request_frame(5, FIELD_CT_CONTROL, control_body(POWER_OFF, 0))) ==
        "1002411a090805f20304080330" "01eafc00");
}

static void test_decode_handshake_response() {
  Decoded d = decode(cobs(hex("02 14 22 0b 08 01 aa 01 06 08 03 22 02 08 21 0a 78")));
  CHECK(d.result == DecodeResult::OK);
  CHECK(d.route == 0x14);
  CHECK(d.count == 1);
  const Message &m = d.messages[0];
  CHECK(m.kind == TOP_RESPONSE);
  CHECK(m.has_req_id && m.req_id == 1);
  CHECK(m.has_state);
  CHECK(m.state.power == 3 && m.state.suction == 33);
  CHECK(!m.state.is_on());
  CHECK(m.state_from_query);
}

static void test_decode_control_response() {
  struct {
    const char *payload;
    uint8_t req_id;
    int power;
  } cases[] = {
      {"02 14 22 0d 08 04 f2 03 08 08 01 22 02 08 21 30 01 c6 98", 4, 1},
      {"02 14 22 0d 08 05 f2 03 08 08 03 22 02 08 21 30 01 c5 46", 5, 3},
  };
  for (const auto &c : cases) {
    Decoded d = decode(cobs(hex(c.payload)));
    CHECK(d.result == DecodeResult::OK);
    CHECK(d.count == 1);
    CHECK(d.messages[0].req_id == c.req_id);
    CHECK(d.messages[0].has_state);
    CHECK(d.messages[0].state.power == c.power && d.messages[0].state.suction == 33);
    CHECK(!d.messages[0].state_from_query);
  }
  CHECK(decode(cobs(hex(cases[0].payload))).messages[0].state.is_on());
}

static void test_decode_identify_ack() {
  Decoded d = decode(cobs(hex("02 14 22 05 08 02 d2 02 00 e8 5a")));
  CHECK(d.result == DecodeResult::OK);
  CHECK(d.count == 1);
  CHECK(d.messages[0].req_id == 2);
  CHECK(!d.messages[0].has_state);
}

static void test_event() {
  Bytes proto = len_field(TOP_EVENT, len_field(7, varint_field(1, 1)));
  Bytes frame(MAX_TX_FRAME);
  frame.resize(encode_frame(proto.data(), proto.size(), ROUTE_APP_TO_MAIN, frame.data(), frame.size()));
  CHECK(!frame.empty() && frame.back() == 0);
  frame.pop_back();
  Decoded d = decode(frame);
  CHECK(d.count == 1);
  CHECK(d.messages[0].kind == TOP_EVENT);
  CHECK(!d.messages[0].has_req_id);
  CHECK(d.messages[0].has_state && d.messages[0].state.power == 1 && !d.messages[0].state.has_suction());
}

static void test_requests_are_ignored() {
  Bytes proto = concat({proto_request(1, FIELD_STATE), varint_field(9, 1)});
  Frame frame;
  frame.route = 0x41;
  frame.proto = proto.data();
  frame.proto_len = proto.size();
  Message msgs[MAX_MESSAGES];
  CHECK(parse_messages(frame, msgs, MAX_MESSAGES) == 0);
}

static void test_crc() {
  CHECK(crc16(nullptr, 0) == 0);
  Bytes b = hex("0241 1a050801aa0100");
  CHECK(crc16(b.data(), b.size()) == 0x85A6);
}

static void test_cobs_roundtrip() {
  std::vector<Bytes> cases = {{}, {0}, {0, 0}, {0x11, 0x22, 0x00, 0x33}};
  Bytes r1;
  for (int i = 1; i < 255; i++)
    r1.push_back(static_cast<uint8_t>(i));
  cases.push_back(r1);
  Bytes r2;
  for (int k = 0; k < 2; k++)
    for (int i = 1; i < 256; i++)
      r2.push_back(static_cast<uint8_t>(i));
  cases.push_back(r2);
  cases.push_back(Bytes(300, 0));
  for (const auto &data : cases) {
    Bytes enc = cobs(data);
    CHECK(!enc.empty());
    CHECK(std::find(enc.begin(), enc.end(), 0) == enc.end());
    Bytes dec(data.size() + 8);
    size_t n = 0;
    CHECK(cobs_decode(enc.data(), enc.size(), dec.data(), dec.size(), n));
    dec.resize(n);
    CHECK(dec == data);
  }
  // Output buffer bounds: one byte too small fails, both ways.
  Bytes data = {1, 2, 3, 0, 4};
  Bytes enc = cobs(data);
  Bytes small(enc.size() - 1);
  CHECK(cobs_encode(data.data(), data.size(), small.data(), small.size()) == 0);
  Bytes dec(data.size() - 1);
  size_t n = 0;
  CHECK(!cobs_decode(enc.data(), enc.size(), dec.data(), dec.size(), n));
}

static void test_cobs_errors() {
  uint8_t out[16];
  size_t n;
  Bytes a = hex("05 01");
  CHECK(!cobs_decode(a.data(), a.size(), out, sizeof(out), n));
  Bytes b = hex("02 01 00");
  CHECK(!cobs_decode(b.data(), b.size(), out, sizeof(out), n));
}

static void test_frame_errors() {
  CHECK(decode(cobs({0x02, 0x41, 0x00})).result == DecodeResult::TOO_SHORT);
  CHECK(decode(cobs({0x02, 0x41, 0x00, 0x00, 0x00})).result == DecodeResult::BAD_CRC);
  Bytes p = {0x03, 0x41};
  uint16_t crc = crc16(p.data(), p.size());
  p.push_back(static_cast<uint8_t>(crc >> 8));
  p.push_back(static_cast<uint8_t>(crc & 0xFF));
  CHECK(decode(cobs(p)).result == DecodeResult::BAD_START);
  CHECK(decode(hex("05 01")).result == DecodeResult::BAD_COBS);
  // A block longer than the scratch buffer is rejected, not overflowed.
  Bytes big(MAX_BLOCK + 50, 0x01);
  CHECK(decode(big).result == DecodeResult::BAD_COBS);
}

static void test_frame_decoder_chunks() {
  Bytes first = request_frame(1, FIELD_STATE, {});
  Bytes second = request_frame(2, FIELD_STATE, {});
  Bytes stream = concat({{0x00}, first, second});
  FrameDecoder decoder;
  std::vector<Bytes> blocks;
  for (size_t start = 0; start < stream.size(); start += 5) {
    size_t len = std::min<size_t>(5, stream.size() - start);
    decoder.feed(stream.data() + start, len,
                 [&](const uint8_t *block, size_t n) { blocks.emplace_back(block, block + n); });
  }
  CHECK(blocks.size() == 2);
  if (blocks.size() == 2) {
    CHECK(decode(blocks[0]).proto == proto_request(1, FIELD_STATE));
    CHECK(decode(blocks[1]).proto == proto_request(2, FIELD_STATE));
  }
}

static void test_frame_decoder_overflow_and_reset() {
  FrameDecoder decoder;
  int calls = 0;
  auto cb = [&](const uint8_t *, size_t) { calls++; };
  Bytes garbage(MAX_BLOCK + 1, 0x01);
  decoder.feed(garbage.data(), garbage.size(), cb);
  uint8_t zero = 0;
  decoder.feed(&zero, 1, cb);
  CHECK(calls == 0);
  // Resynchronised: the next frame comes through.
  Bytes frame = request_frame(3, FIELD_STATE, {});
  decoder.feed(frame.data(), frame.size(), cb);
  CHECK(calls == 1);
  uint8_t partial[2] = {5, 6};
  decoder.feed(partial, 2, cb);
  CHECK(decoder.pending() == 2);
  decoder.reset();
  decoder.feed(&zero, 1, cb);
  CHECK(calls == 1);
}

static void test_varint() {
  CHECK(varint_field(1, 0) == hex("08 00"));
  uint8_t buf[8];
  Writer w(buf, sizeof(buf));
  w.varint(300);
  CHECK(w.size() == 2 && buf[0] == 0xac && buf[1] == 0x02);
  CHECK(varint_size(0) == 1 && varint_size(127) == 1 && varint_size(128) == 2 && varint_size(300) == 2);
  Bytes f = varint_field(62, 300);
  Reader r(f.data(), f.size());
  Field field;
  CHECK(r.next(field));
  CHECK(field.number == 62 && field.wire == WIRE_VARINT && field.value == 300);
  CHECK(!r.next(field) && !r.error());
  // Writer overflow is reported, never written past the end.
  uint8_t tiny[1];
  Writer t(tiny, sizeof(tiny));
  t.varint(300);
  CHECK(t.overflow());
}

static void test_fixed_width_fields() {
  Bytes data = {1 << 3 | 1, 5, 0, 0, 0, 0, 0, 0, 0, 2 << 3 | 5, 7, 0, 0, 0};
  Reader r(data.data(), data.size());
  Field f;
  CHECK(r.next(f) && f.number == 1 && f.value == 5);
  CHECK(r.next(f) && f.number == 2 && f.value == 7);
  CHECK(!r.next(f) && !r.error());
  Bytes bad = {1 << 3 | 3};
  Reader rb(bad.data(), bad.size());
  CHECK(!rb.next(f) && rb.error());
}

static void test_truncated() {
  const char *cases[] = {
      "08",                                // varint missing
      "08 80",                             // truncated varint
      "0a 05 01",                          // truncated length-delimited
      "09 01",                             // truncated 64 bit
      "0d 01",                             // truncated 32 bit
      "08 ff ff ff ff ff ff ff ff ff ff 01",  // varint too long
      "08 ff ff ff ff ff ff ff ff ff 02",  // 10th varint byte overflows 64 bits
      "00 01",                             // field number 0
      "f8 ff ff ff 1f 01",                 // field number 2^30-1 (> 2^29-1)
      "0a ff ff ff ff ff ff ff ff 7f",     // huge length
  };
  for (const char *c : cases) {
    Bytes b = hex(c);
    Reader r(b.data(), b.size());
    Field f;
    while (r.next(f)) {
    }
    CHECK(r.error());
  }
  // A malformed response makes the whole frame invalid.
  Bytes proto = len_field(TOP_RESPONSE, hex("08"));
  Frame frame;
  frame.proto = proto.data();
  frame.proto_len = proto.size();
  Message msgs[MAX_MESSAGES];
  CHECK(parse_messages(frame, msgs, MAX_MESSAGES) == -1);
}

static void test_ct_control_body() {
  CHECK(control_body(0, 50) == hex("2202083230 01"));
  CHECK(control_body(POWER_ON, 20) == hex("0801220208143001"));
  CHECK(identify(false).empty());
  CHECK(control_body(0, 10).empty());
  CHECK(control_body(0, 101).empty());
  // The largest request fits into one frame buffer and needs two 20-byte chunks.
  Bytes frame = request_frame(127, FIELD_CT_CONTROL, control_body(POWER_ON, 100));
  CHECK(!frame.empty());
  CHECK(frame.size() > MAX_CHUNK && frame.size() <= 2 * MAX_CHUNK);
  Bytes block(frame.begin(), frame.end() - 1);
  Decoded d = decode(block);
  CHECK(d.result == DecodeResult::OK);
  CHECK(d.count == 0);  // a request, not a response
}

static void test_state_merge_and_parse() {
  CTState state;
  state.power = 1;
  state.suction = 50;
  CTState other;
  other.power = 3;
  CTState merged = state.merged(other);
  CHECK(merged.power == 3 && merged.suction == 50);
  CHECK(!CTState().is_on() && CTState().empty());
  CTState auto_mode;
  auto_mode.power = POWER_AUTO;
  CHECK(!auto_mode.is_on());

  Bytes inner = concat({len_field(4, varint_field(1, 200)), varint_field(9, 1)});
  Bytes proto = len_field(TOP_RESPONSE, concat({varint_field(1, 3), len_field(FIELD_STATE, inner)}));
  Frame frame;
  frame.route = 0x14;
  frame.proto = proto.data();
  frame.proto_len = proto.size();
  Message msgs[MAX_MESSAGES];
  CHECK(parse_messages(frame, msgs, MAX_MESSAGES) == 1);
  CHECK(msgs[0].has_state && msgs[0].state.empty());
  CHECK(msgs[0].req_id == 3);
}

static void test_req_id_wrap() {
  CHECK(next_req_id(1) == 2);
  CHECK(next_req_id(126) == 127);
  CHECK(next_req_id(127) == 1);
  uint8_t id = 1;
  for (int i = 0; i < 1000; i++) {
    id = next_req_id(id);
    CHECK(id >= 1 && id <= MAX_REQ_ID);
  }
}

static void test_several_messages_in_one_frame() {
  // A response plus an event, more messages than the output array holds.
  Bytes resp = len_field(TOP_RESPONSE, concat({varint_field(1, 9), len_field(FIELD_CT_CONTROL, varint_field(1, 1))}));
  Bytes ev = len_field(TOP_EVENT, len_field(EVENT_CT_STATE, varint_field(1, 3)));
  Bytes proto = concat({resp, ev, ev, ev, ev, ev});
  Frame frame;
  frame.proto = proto.data();
  frame.proto_len = proto.size();
  Message msgs[2];
  CHECK(parse_messages(frame, msgs, 2) == 2);
  CHECK(msgs[0].kind == TOP_RESPONSE && msgs[0].req_id == 9 && msgs[0].state.power == 1);
  CHECK(msgs[1].kind == TOP_EVENT && msgs[1].state.power == 3);
}

int main() {
  test_encode_verified_frames();
  test_decode_handshake_response();
  test_decode_control_response();
  test_decode_identify_ack();
  test_event();
  test_requests_are_ignored();
  test_crc();
  test_cobs_roundtrip();
  test_cobs_errors();
  test_frame_errors();
  test_frame_decoder_chunks();
  test_frame_decoder_overflow_and_reset();
  test_varint();
  test_fixed_width_fields();
  test_truncated();
  test_ct_control_body();
  test_state_merge_and_parse();
  test_req_id_wrap();
  test_several_messages_in_one_frame();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
