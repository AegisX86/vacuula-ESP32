/*
 * Vacuula ESP32, containers that live in PSRAM
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Arduino only sends allocations of 4 KB and up to PSRAM by itself. The
 * run store keeps a dozen small strings per stored run, a few hundred runs
 * deep, which would quietly eat 100+ KB of internal RAM. pstring and
 * pvector put those in PSRAM instead (plain malloc on a PC).
 */
#pragma once

#include <cstddef>
#include <new>
#include <string>
#include <vector>

#include "platform.h"

template <class T>
struct PsAlloc {
  using value_type = T;
  PsAlloc() = default;
  template <class Other>
  PsAlloc(const PsAlloc<Other>&) {}

  T* allocate(size_t count) {
    void* block = plat::ps_alloc(count * sizeof(T));
    if (!block) throw std::bad_alloc();  /* caught per thread, see gen4_server.cpp */
    return static_cast<T*>(block);
  }
  void deallocate(T* block, size_t) { plat::ps_free(block); }

  template <class Other>
  bool operator==(const PsAlloc<Other>&) const { return true; }
  template <class Other>
  bool operator!=(const PsAlloc<Other>&) const { return false; }
};

using pstring = std::basic_string<char, std::char_traits<char>, PsAlloc<char>>;
template <class T>
using pvector = std::vector<T, PsAlloc<T>>;

inline std::string to_std(const pstring& text) { return std::string(text.data(), text.size()); }
inline pstring to_ps(const std::string& text) { return pstring(text.data(), text.size()); }
