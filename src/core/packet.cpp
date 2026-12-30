/*
 * Vacuula ESP32, Gen4 packet framing
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#include "packet.h"

#include <cstring>

#include "platform.h"

PacketAssembler::~PacketAssembler() { reset(); }

void PacketAssembler::reset() {
  if (body_) plat::big_free(body_);
  body_ = nullptr;
  header_bytes_ = 0;
  body_length_ = 0;
  body_bytes_ = 0;
}

PacketAssembler::Result PacketAssembler::feed(const uint8_t* data, size_t length, const Handler& on_packet) {
  while (length > 0) {
    /* Still collecting the 4-byte length prefix? */
    if (header_bytes_ < 4) {
      size_t take = 4 - header_bytes_;
      if (take > length) take = length;
      memcpy(header_ + header_bytes_, data, take);
      header_bytes_ += take;
      data += take;
      length -= take;
      if (header_bytes_ < 4) break;

      body_length_ = (static_cast<size_t>(header_[0]) << 24) | (static_cast<size_t>(header_[1]) << 16) |
                     (static_cast<size_t>(header_[2]) << 8) | static_cast<size_t>(header_[3]);
      body_bytes_ = 0;
      /* Checked before allocating anything, so a peer can't make us
         reserve memory just by sending a large number. */
      if (body_length_ > max_length_) {
        rejected_length_ = body_length_;
        reset();
        return Result::TooLarge;
      }
      if (body_length_ == 0) {
        uint8_t empty[1] = {0};
        on_packet(empty, 0);
        reset();
        continue;
      }
      /* +1 for the terminating NUL; max_length_ is far below SIZE_MAX, so
         this can't wrap even with a 32-bit size_t. */
      body_ = static_cast<uint8_t*>(plat::big_alloc(body_length_ + 1));
      if (!body_) {
        rejected_length_ = body_length_;
        reset();
        return Result::NoMemory;
      }
    }

    size_t take = body_length_ - body_bytes_;
    if (take > length) take = length;
    memcpy(body_ + body_bytes_, data, take);
    body_bytes_ += take;
    data += take;
    length -= take;

    if (body_bytes_ == body_length_) {
      body_[body_length_] = 0;
      on_packet(body_, body_length_);
      reset();
    }
  }
  return Result::Ok;
}

void encode_packet_header(size_t length, uint8_t header[4]) {
  header[0] = static_cast<uint8_t>((length >> 24) & 0xFF);
  header[1] = static_cast<uint8_t>((length >> 16) & 0xFF);
  header[2] = static_cast<uint8_t>((length >> 8) & 0xFF);
  header[3] = static_cast<uint8_t>(length & 0xFF);
}
