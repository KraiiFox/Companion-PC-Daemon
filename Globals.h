#ifndef GLOBALS_H
#define GLOBALS_H

#include <mutex>
#include <atomic>
#include "UnifiedPacket.h"

extern UnifiedPacket globalState;
extern std::mutex stateMutex;
extern std::atomic<bool> artJustChanged;

#endif // GLOBALS_H
