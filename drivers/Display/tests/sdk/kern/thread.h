#pragma once
// Host stand-in for the two kern/thread.h calls the framebuffer's power record uses.
#include <mach/mach_types.h>
#include <stdint.h>
#include <functional>
#include <thread>
inline thread_t current_thread() { return thread_t(0); }
inline uint64_t thread_tid(thread_t) { return uint64_t(std::hash<std::thread::id>()(std::this_thread::get_id())); }
