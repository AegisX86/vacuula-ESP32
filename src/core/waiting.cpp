/*
 * Vacuula ESP32, web requests parked while a robot answers
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Locking: parked_mutex, then a PendingReply's mutex, never the other way
 * round. Registry::fulfill() sets `done` under the reply's mutex and only
 * calls on_answer (which takes parked_mutex) after releasing it.
 */
#include "waiting.h"

#include <algorithm>
#include <cstddef>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "config.h"
#include "headroom.h"
#include "log.h"
#include "platform.h"

static const char* TAG = "http";

namespace {

struct ParkedRequest {
  std::shared_ptr<WaitingResponse> waiting;
  SendParkedResponse send;
};

std::mutex parked_mutex;
std::condition_variable parked_changed;
std::vector<ParkedRequest> parked_requests;
bool wake_pending = false;  /* an answer arrived or a request was parked */

std::once_flag answer_thread_once;
bool answer_thread_running = false;

/* The longest the answer thread sleeps without looking, as a backstop.
   Deadlines and answers wake it sooner. */
constexpr int64_t LONGEST_SLEEP_MS = 1000;

bool is_answered(const WaitingResponse& waiting) {
  std::lock_guard<std::mutex> lock(waiting.pending->mutex);
  return waiting.pending->done;
}

void wake_answer_thread() {
  {
    std::lock_guard<std::mutex> lock(parked_mutex);
    wake_pending = true;
  }
  parked_changed.notify_one();
}

/* Moves every request that is answered or past its deadline into
   `finished`. Called with parked_mutex held. Both vectors were given room
   for HTTP_MAX_WAITING_COMMANDS up front, so nothing here allocates. */
void take_finished(int64_t now_ms, std::vector<ParkedRequest>& finished) {
  for (size_t index = 0; index < parked_requests.size();) {
    ParkedRequest& entry = parked_requests[index];
    if (is_answered(*entry.waiting) || now_ms >= entry.waiting->deadline_ms) {
      finished.push_back(std::move(entry));
      parked_requests.erase(parked_requests.begin() + static_cast<std::ptrdiff_t>(index));
    } else {
      index++;
    }
  }
}

int64_t sleep_before_next_deadline(int64_t now_ms) {
  int64_t sleep_ms = LONGEST_SLEEP_MS;
  for (const ParkedRequest& entry : parked_requests)
    sleep_ms = std::min(sleep_ms, entry.waiting->deadline_ms - now_ms);
  return std::max<int64_t>(sleep_ms, 1);
}

void answer_thread() {
  std::vector<ParkedRequest> finished;
  finished.reserve(HTTP_MAX_WAITING_COMMANDS);
  std::unique_lock<std::mutex> lock(parked_mutex);
  for (;;) {
    take_finished(plat::uptime_ms(), finished);
    if (finished.empty()) {
      parked_changed.wait_for(lock, std::chrono::milliseconds(sleep_before_next_deadline(plat::uptime_ms())),
                              [] { return wake_pending; });
      wake_pending = false;
      continue;
    }
    /* Sending can block on a slow client; nobody else needs the lock
       meanwhile, and the robot threads must be able to wake us. */
    lock.unlock();
    for (ParkedRequest& entry : finished) {
      try {
        entry.send(entry.waiting->finish());
      } catch (const std::exception& error) {
        VLOGE(TAG, "error while sending a robot's answer: %s", error.what());
      } catch (...) {
        VLOGE(TAG, "unknown error while sending a robot's answer");
      }
    }
    finished.clear();
    note_stack_headroom(ThreadKind::CommandAnswers);
    lock.lock();
  }
}

bool start_answer_thread() {
  std::call_once(answer_thread_once, [] {
    plat::prepare_thread("http-answers", HTTP_ANSWER_STACK_BYTES);
    try {
      {
        std::lock_guard<std::mutex> lock(parked_mutex);
        parked_requests.reserve(HTTP_MAX_WAITING_COMMANDS);
      }
      std::thread(answer_thread).detach();
      answer_thread_running = true;
    } catch (...) {
      VLOGE(TAG, "could not start the thread that sends robot answers");
    }
  });
  return answer_thread_running;
}

}  // namespace

bool waiting_has_room() {
  std::lock_guard<std::mutex> lock(parked_mutex);
  return parked_requests.size() < HTTP_MAX_WAITING_COMMANDS;
}

bool park_until_answered(const std::shared_ptr<WaitingResponse>& waiting, SendParkedResponse send) {
  if (!waiting || !waiting->pending || !start_answer_thread()) return false;
  {
    /* Set before parking: an answer that arrives in between still finds
       the request, because the thread checks `done` itself after waking */
    std::lock_guard<std::mutex> lock(waiting->pending->mutex);
    waiting->pending->on_answer = wake_answer_thread;
  }
  {
    std::lock_guard<std::mutex> lock(parked_mutex);
    if (parked_requests.size() >= HTTP_MAX_WAITING_COMMANDS) return false;
    parked_requests.push_back(ParkedRequest{waiting, std::move(send)});  /* room reserved, no allocation */
    wake_pending = true;
  }
  parked_changed.notify_one();
  return true;
}

HttpResponse wait_until_answered(const WaitingResponse& waiting) {
  {
    std::unique_lock<std::mutex> lock(waiting.pending->mutex);
    const int64_t remaining_ms = std::max<int64_t>(waiting.deadline_ms - plat::uptime_ms(), 0);
    waiting.pending->answered.wait_for(lock, std::chrono::milliseconds(remaining_ms),
                                       [&] { return waiting.pending->done; });
  }
  return waiting.finish();
}

size_t parked_request_count() {
  std::lock_guard<std::mutex> lock(parked_mutex);
  return parked_requests.size();
}
