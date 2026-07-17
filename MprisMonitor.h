#ifndef MPRIS_MONITOR_H
#define MPRIS_MONITOR_H

#include <string>
#include <systemd/sd-bus.h>
#include "UnifiedPacket.h"

#include <sys/types.h>

int getPropertyStringWithTimeout(sd_bus* bus, const char* destination,
        const char* path, const char* interface, const char* member,
        std::string& out_str);

std::string getActivePlayer(sd_bus* bus);
void fireMprisCommandAsync(const std::string& method);

class MprisMonitor {
private:
    sd_bus* bus = nullptr;
public:
    MprisMonitor();
    ~MprisMonitor();
    void pullMetadata(UnifiedPacket& pkt, std::string& artUrlOut, pid_t& playerPidOut);
};

#endif // MPRIS_MONITOR_H
