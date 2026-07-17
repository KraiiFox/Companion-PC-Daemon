#ifndef LOGGING_H
#define LOGGING_H

#include <string>
#include <mutex>

extern std::mutex logMutex;
void logMsg(const char* level, const std::string& msg);

#define LOG_INFO(msg)  logMsg("INFO ", msg)
#define LOG_WARN(msg)  logMsg("WARN ", msg)
#define LOG_ERROR(msg) logMsg("ERROR", msg)
#define LOG_DEBUG(msg) logMsg("DEBUG", msg)

#endif // LOGGING_H
