#include "Logging.h"
#include <iostream>
#include <ctime>

std::mutex logMutex;

void logMsg(const char* level, const std::string& msg) {
    time_t t = time(nullptr);
    struct tm* tm_info = localtime(&t);
    char timeBuf[20];
    strftime(timeBuf, sizeof(timeBuf), "%H:%M:%S", tm_info);
    std::lock_guard<std::mutex> lk(logMutex);
    fprintf(stderr, "[%s] [%s] %s\n", timeBuf, level, msg.c_str());
    fflush(stderr);
}
