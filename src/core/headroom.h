/*
 * Vacuula ESP32, stack headroom tracking
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Every thread's stack comes out of internal RAM, the scarcest memory on
 * the board, so stacks should be as small as they safely can be. The only
 * honest way to size them is to measure: each kind of thread reports the
 * least free stack it has ever had, and /api/debug/status shows it. A
 * figure that stays above a few KB after weeks of use means that stack
 * can shrink; one under 1 KB means it must grow.
 */
#pragma once

#include <string>

enum class ThreadKind { RobotLink, HttpServer, SlowRequest, EventStream, CommandAnswers, Count };

/* Record the calling thread's stack headroom under `kind`. Cheap; call it
   after the deepest work a thread does. Does nothing on a PC. */
void note_stack_headroom(ThreadKind kind);

/* {"robot_link": {"stack": 8192, "least_unused": 3120}, ...};
   least_unused is null until that kind of thread has reported. */
std::string stack_headroom_json();
