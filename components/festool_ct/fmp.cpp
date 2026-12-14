#include "fmp.h"

#include <cstring>

namespace esphome::festool_ct::fmp {

// ---------------------------------------------------------------------------------------------
// Checksum and COBS

uint16_t crc16(const uint8_t *data, size_t len) {
  uint16_t crc = 0;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; bit++)
      crc = (crc & 1) ? static_cast<uint16_t>((crc >> 1) ^ 0xA001) : static_cast<uint16_t>(crc >> 1);
  }
  return crc;
}

size_t cobs_encode(const uint8_t *in, size_t len, uint8_t *out, size_t out_size) {
  // Same block layout as the Python reference: a full block of 254 non-zero bytes gets code 0xFF,
  // and the data always ends with one (possibly empty) block.
  size_t out_len = 0;
  size_t code_pos = 0;
  uint8_t code = 1;
  if (out_size < 1)
    return 0;
  out_len = 1;  // placeholder for the first code byte
  for (size_t i = 0; i < len; i++) {
    if (in[i] == 0) {
      out[code_pos] = code;
      if (out_len >= out_size)
        return 0;
      code_pos = out_len++;
      code = 1;
      continue;
    }
    if (out_len >= out_size)
      return 0;
    out[out_len++] = in[i];
    code++;
    if (code == 0xFF) {
      out[code_pos] = code;
      if (out_len >= out_size)
        return 0;
      code_pos = out_len++;
      code = 1;
    }
  }
  out[code_pos] = code;
  return out_len;
}

bool cobs_decode(const uint8_t *in, size_t len, uint8_t *out, size_t out_size, size_t &out_len) {
  out_len = 0;
  size_t index = 0;
  while (index < len) {
    const uint8_t code = in[index];
    if (code == 0)
      return false;  // zero byte inside a COBS block
    const size_t end = index + code;
    if (end > len)
      return false;  // truncated block
    const size_t n = code - 1;
    if (n > out_size - out_len)
      return false;
    if (n > 0)
      memcpy(out + out_len, in + index + 1, n);
    out_len += n;
    index = end;
    if (code != 0xFF && index < len) {
      if (out_len >= out_size)
        return false;
      out[out_len++] = 0;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------------------------
// Protobuf writer

size_t varint_size(uint64_t value) {
  size_t n = 1;
  while (value >= 0x80) {
    value >>= 7;
    n++;
  }
  return n;
}

void Writer::byte(uint8_t b) {
  if (this->len_ >= this->cap_) {
    this->overflow_ = true;
    return;
  }
  this->buf_[this->len_++] = b;
}

void Writer::bytes(const uint8_t *data, size_t len) {
  if (len > this->cap_ - this->len_) {
    this->overflow_ = true;
    return;
  }
  if (len > 0)
    memcpy(this->buf_ + this->len_, data, len);
  this->len_ += len;
}

void Writer::varint(uint64_t value) {
  while (value >= 0x80) {
    this->byte(static_cast<uint8_t>(value | 0x80));
    value >>= 7;
  }
  this->byte(static_cast<uint8_t>(value));
}

void Writer::varint_field(uint32_t number, uint64_t value) {
  this->varint((static_cast<uint64_t>(number) << 3) | WIRE_VARINT);
  this->varint(value);
}

void Writer::len_field(uint32_t number, const uint8_t *data, size_t len) {
  this->varint((static_cast<uint64_t>(number) << 3) | WIRE_LEN);
  this->varint(len);
  this->bytes(data, len);
}

// ---------------------------------------------------------------------------------------------
// Protobuf reader

bool Reader::read_varint_(uint64_t &value) {
  value = 0;
  unsigned shift = 0;
  while (true) {
    if (this->pos_ >= this->len_)
      return false;  // truncated varint
    const uint8_t b = this->data_[this->pos_++];
    // The 10th byte (shift 63) may only carry the top bit; anything more overflows 64 bits.
    if (shift == 63 && (b & 0x7E) != 0)
      return false;
    value |= static_cast<uint64_t>(b & 0x7F) << shift;
    if ((b & 0x80) == 0)
      return true;
    shift += 7;
    if (shift > 63)
      return false;  // varint too long
  }
}

bool Reader::next(Field &field) {
  if (this->error_ || this->pos_ >= this->len_)
    return false;
  uint64_t tag;
  if (!this->read_varint_(tag)) {
    this->error_ = true;
    return false;
  }
  // Field numbers are 1..2^29-1; a larger one would alias a known field after narrowing.
  if ((tag >> 3) == 0 || (tag >> 3) > 0x1FFFFFFFULL) {
    this->error_ = true;
    return false;
  }
  field = Field{};
  field.number = static_cast<uint32_t>(tag >> 3);
  field.wire = static_cast<uint8_t>(tag & 0x07);
  const size_t remaining = this->len_ - this->pos_;
  switch (field.wire) {
    case WIRE_VARINT:
      if (!this->read_varint_(field.value)) {
        this->error_ = true;
        return false;
      }
      return true;
    case WIRE_LEN: {
      uint64_t length;
      if (!this->read_varint_(length) || length > this->len_ - this->pos_) {
        this->error_ = true;
        return false;
      }
      field.data = this->data_ + this->pos_;
      field.len = static_cast<size_t>(length);
      this->pos_ += field.len;
      return true;
    }
    case WIRE_I64:
      if (remaining < 8) {
        this->error_ = true;
        return false;
      }
      for (int i = 7; i >= 0; i--)
        field.value = (field.value << 8) | this->data_[this->pos_ + i];
      this->pos_ += 8;
      return true;
    case WIRE_I32:
      if (remaining < 4) {
        this->error_ = true;
        return false;
      }
      for (int i = 3; i >= 0; i--)
        field.value = (field.value << 8) | this->data_[this->pos_ + i];
      this->pos_ += 4;
      return true;
    default:
      this->error_ = true;  // unsupported wire type
      return false;
  }
}

// ---------------------------------------------------------------------------------------------
// Requests

size_t ct_control_body(uint8_t power, int suction, uint8_t *out, size_t cap) {
  Writer w(out, cap);
  if (power != 0)
    w.varint_field(CT_POWER, power);
  if (suction != 0) {
    if (suction < SUCTION_MIN || suction > SUCTION_MAX)
      return 0;
    uint8_t inner[4];
    Writer iw(inner, sizeof(inner));
    iw.varint_field(CT_SUCTION_PERCENT, static_cast<uint64_t>(suction));
    w.len_field(CT_SUCTION, inner, iw.size());
  }
  w.varint_field(CT_ORIGIN, ORIGIN_APP);
  return w.ok() ? w.size() : 0;
}

size_t identify_body(bool enable, uint8_t *out, size_t cap) {
  if (!enable)
    return 0;
  Writer w(out, cap);
  w.varint_field(1, 1);
  w.varint_field(2, IDENTIFY_SECONDS);
  return w.ok() ? w.size() : 0;
}

size_t build_request(uint8_t req_id, uint32_t command_field, const uint8_t *body, size_t body_len, uint8_t *out,
                     size_t cap) {
  uint8_t inner[MAX_TX_FRAME];
  Writer iw(inner, sizeof(inner));
  iw.varint_field(FIELD_REQ_ID, req_id);
  iw.len_field(command_field, body, body_len);
  if (!iw.ok())
    return 0;
  Writer w(out, cap);
  w.len_field(TOP_REQUEST, inner, iw.size());
  return w.ok() ? w.size() : 0;
}

size_t encode_frame(const uint8_t *proto, size_t proto_len, uint8_t route, uint8_t *out, size_t cap) {
  uint8_t payload[MAX_TX_FRAME];
  if (proto_len > sizeof(payload) - 4)
    return 0;
  payload[0] = FRAME_START;
  payload[1] = route;
  if (proto_len > 0)
    memcpy(payload + 2, proto, proto_len);
  const size_t n = proto_len + 2;
  const uint16_t crc = crc16(payload, n);
  payload[n] = static_cast<uint8_t>(crc >> 8);
  payload[n + 1] = static_cast<uint8_t>(crc & 0xFF);
  if (cap < 1)
    return 0;
  const size_t encoded = cobs_encode(payload, n + 2, out, cap - 1);
  if (encoded == 0)
    return 0;
  out[encoded] = 0x00;
  return encoded + 1;
}

size_t encode_request_frame(uint8_t req_id, uint32_t command_field, const uint8_t *body, size_t body_len,
                            uint8_t *out, size_t cap, uint8_t route) {
  uint8_t proto[MAX_TX_FRAME];
  const size_t proto_len = build_request(req_id, command_field, body, body_len, proto, sizeof(proto));
  if (proto_len == 0)
    return 0;
  return encode_frame(proto, proto_len, route, out, cap);
}

// ---------------------------------------------------------------------------------------------
// Frames, responses, events

const char *decode_result_str(DecodeResult result) {
  switch (result) {
    case DecodeResult::OK:
      return "ok";
    case DecodeResult::BAD_COBS:
      return "malformed COBS block";
    case DecodeResult::TOO_SHORT:
      return "frame too short";
    case DecodeResult::BAD_CRC:
      return "CRC mismatch";
    case DecodeResult::BAD_START:
      return "unexpected start byte";
    case DecodeResult::BAD_PROTOBUF:
      return "malformed protobuf";
    default:
      return "?";
  }
}

DecodeResult decode_frame(const uint8_t *block, size_t len, uint8_t *scratch, size_t scratch_size, Frame &frame) {
  size_t raw_len = 0;
  if (!cobs_decode(block, len, scratch, scratch_size, raw_len))
    return DecodeResult::BAD_COBS;
  if (raw_len < 4)
    return DecodeResult::TOO_SHORT;
  const size_t payload_len = raw_len - 2;
  const uint16_t crc = static_cast<uint16_t>((scratch[payload_len] << 8) | scratch[payload_len + 1]);
  if (crc16(scratch, payload_len) != crc)
    return DecodeResult::BAD_CRC;
  if (scratch[0] != FRAME_START)
    return DecodeResult::BAD_START;
  frame.route = scratch[1];
  frame.proto = scratch + 2;
  frame.proto_len = payload_len - 2;
  return DecodeResult::OK;
}

bool parse_ct_state(const uint8_t *data, size_t len, CTState &state) {
  state = CTState{};
  Reader reader(data, len);
  Field field;
  while (reader.next(field)) {
    if (field.number == CT_POWER && field.wire == WIRE_VARINT) {
      state.power = static_cast<int16_t>(field.value > 0x7FFF ? 0x7FFF : field.value);
    } else if (field.number == CT_SUCTION && field.wire == WIRE_LEN) {
      // Last value of inner field 1 wins; it only counts if it is a varint 0..100.
      Reader inner(field.data, field.len);
      Field f;
      bool has = false;
      uint64_t percent = 0;
      while (inner.next(f)) {
        if (f.number == CT_SUCTION_PERCENT) {
          has = f.wire == WIRE_VARINT;
          percent = f.value;
        }
      }
      if (inner.error())
        return false;
      if (has && percent <= static_cast<uint64_t>(SUCTION_MAX))
        state.suction = static_cast<int16_t>(percent);
    }
  }
  return !reader.error();
}

/// Last occurrence of one field inside a message ("last value wins", like a dict in Python).
struct LastField {
  bool present{false};
  Field field;
  void set(const Field &f) {
    this->present = true;
    this->field = f;
  }
  bool is_len() const { return this->present && this->field.wire == WIRE_LEN; }
};

int parse_messages(const Frame &frame, Message *out, size_t max) {
  size_t count = 0;
  Reader top(frame.proto, frame.proto_len);
  Field tf;
  while (top.next(tf)) {
    if ((tf.number != TOP_RESPONSE && tf.number != TOP_EVENT) || tf.wire != WIRE_LEN)
      continue;
    LastField req_id, state, control, event_state;
    Reader inner(tf.data, tf.len);
    Field f;
    while (inner.next(f)) {
      switch (f.number) {
        case FIELD_REQ_ID:
          req_id.set(f);
          break;
        case FIELD_STATE:
          state.set(f);
          break;
        case FIELD_CT_CONTROL:
          control.set(f);
          break;
        case EVENT_CT_STATE:
          event_state.set(f);
          break;
        default:
          break;  // unknown fields are skipped (their content is not parsed)
      }
    }
    if (inner.error())
      return -1;

    Message msg;
    msg.kind = tf.number;
    msg.route = frame.route;
    if (req_id.present && req_id.field.wire == WIRE_VARINT && req_id.field.value <= 0xFF) {
      msg.has_req_id = true;
      msg.req_id = static_cast<uint8_t>(req_id.field.value);
    }
    msg.state_from_query = state.present;
    const LastField *source = nullptr;
    if (tf.number == TOP_RESPONSE) {
      if (state.is_len()) {
        source = &state;
      } else if (control.is_len()) {
        source = &control;
      }
    } else if (event_state.is_len()) {
      source = &event_state;
    }
    if (source != nullptr) {
      if (!parse_ct_state(source->field.data, source->field.len, msg.state))
        return -1;
      msg.has_state = true;
    }
    if (count < max)
      out[count++] = msg;
  }
  if (top.error())
    return -1;
  return static_cast<int>(count);
}

}  // namespace esphome::festool_ct::fmp
