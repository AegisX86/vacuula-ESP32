/*
 * Vacuula ESP32, Gen4 packet framing
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * On the TLS link every message is a 4-byte big-endian length followed by
 * that many bytes (upstream gen4/init.py recv_packet). TLS delivers bytes
 * in arbitrary chunks, so PacketAssembler collects them until a whole
 * packet is there and hands it out.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

class PacketAssembler {
 public:
  enum class Result { Ok, TooLarge, NoMemory };
  /* Called once per complete packet. The data is writable (maps.create
     decodes its base64 in place), NUL-terminated for convenience, and
     freed as soon as the callback returns. */
  using Handler = std::function<void(uint8_t* data, size_t length)>;

  explicit PacketAssembler(size_t max_length) : max_length_(max_length) {}
  ~PacketAssembler();
  PacketAssembler(const PacketAssembler&) = delete;
  PacketAssembler& operator=(const PacketAssembler&) = delete;

  /* Feed received bytes; may call on_packet zero or more times. After
     TooLarge or NoMemory the connection should be closed, since the
     stream can no longer be followed. */
  Result feed(const uint8_t* data, size_t length, const Handler& on_packet);

  /* The limit can grow once the peer has proven it is a robot (login). */
  void set_max_length(size_t max_length) { max_length_ = max_length; }
  size_t rejected_length() const { return rejected_length_; }

 private:
  void reset();

  size_t max_length_;
  uint8_t header_[4] = {0, 0, 0, 0};
  size_t header_bytes_ = 0;      /* how much of the length prefix we have */
  uint8_t* body_ = nullptr;      /* allocated once the length is known */
  size_t body_length_ = 0;
  size_t body_bytes_ = 0;        /* how much of the body we have */
  size_t rejected_length_ = 0;   /* length of the packet we refused, for the log */
};

/* The 4-byte length prefix for a body of `length` bytes. */
void encode_packet_header(size_t length, uint8_t header[4]);
