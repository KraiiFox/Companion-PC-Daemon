#include "MprisMonitor.h"
#include "Logging.h"
#include <cstring>
#include <thread>

int getPropertyStringWithTimeout(sd_bus* bus, const char* destination,
        const char* path, const char* interface, const char* member,
        std::string& out_str) {
    sd_bus_message* m = nullptr;
    int r = sd_bus_message_new_method_call(bus, &m, destination, path,
                "org.freedesktop.DBus.Properties", "Get");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "ss", interface, member);
    if (r < 0) { sd_bus_message_unref(m); return r; }
    sd_bus_message* reply = nullptr;
    sd_bus_error error = SD_BUS_ERROR_NULL;
    r = sd_bus_call(bus, m, 50000, &error, &reply);
    sd_bus_message_unref(m);
    if (r < 0) { sd_bus_error_free(&error); return r; }
    const char* val = nullptr;
    r = sd_bus_message_read(reply, "v", "s", &val);
    if (r >= 0 && val) out_str = val;
    sd_bus_message_unref(reply);
    return r;
}

std::string getActivePlayer(sd_bus* bus) {
    char** names = nullptr;
    if (sd_bus_list_names(bus, &names, nullptr) < 0) return "";
    std::string fallback, active;
    for (char** p = names; *p; p++) {
        std::string name = *p;
        if (name.rfind("org.mpris.MediaPlayer2.", 0) == 0) {
            std::string status;
            if (getPropertyStringWithTimeout(bus, name.c_str(),
                    "/org/mpris/MediaPlayer2",
                    "org.mpris.MediaPlayer2.Player",
                    "PlaybackStatus", status) >= 0) {
                if (status == "Playing") { active = name; break; }
                else if (fallback.empty() &&
                         (status == "Paused" || status == "Stopped"))
                    fallback = name;
            }
        }
    }
    if (names) { for (char** p = names; *p; p++) free(*p); free(names); }
    return !active.empty() ? active : fallback;
}

void fireMprisCommandAsync(const std::string& method) {
    LOG_INFO("MPRIS command: " + method);
    std::thread([method]() {
        sd_bus* local_bus = nullptr;
        if (sd_bus_open_user(&local_bus) >= 0) {
            std::string player = getActivePlayer(local_bus);
            if (!player.empty()) {
                sd_bus_error err = SD_BUS_ERROR_NULL;
                int r = sd_bus_call_method(local_bus, player.c_str(),
                            "/org/mpris/MediaPlayer2",
                            "org.mpris.MediaPlayer2.Player",
                            method.c_str(), &err, nullptr, "");
                if (r < 0)
                    LOG_WARN("MPRIS call failed: " + std::string(err.message ? err.message : "unknown"));
                sd_bus_error_free(&err);
            } else {
                LOG_WARN("MPRIS: no active player found for command " + method);
            }
            sd_bus_unref(local_bus);
        }
    }).detach();
}

MprisMonitor::MprisMonitor() {
    if (sd_bus_open_user(&bus) < 0)
        LOG_ERROR("Failed to open D-Bus user session for MPRIS");
}

MprisMonitor::~MprisMonitor() {
    if (bus) sd_bus_unref(bus);
}

void MprisMonitor::pullMetadata(UnifiedPacket& pkt, std::string& artUrlOut, pid_t& playerPidOut) {
    playerPidOut = 0;
    if (!bus) return;
    std::string player = getActivePlayer(bus);
    if (player.empty()) {
        strncpy(pkt.mediaTitle, "Standby", 39);
        pkt.mediaTitle[39] = '\0';
        memset(pkt.mediaArtist, 0, sizeof(pkt.mediaArtist));
        pkt.mediaPos = 0;
        pkt.mediaDur = 0;
        pkt.isPlaying = false;
        artUrlOut = "";
        return;
    }

    sd_bus_creds* creds = nullptr;
    if (sd_bus_get_name_creds(bus, player.c_str(), SD_BUS_CREDS_PID, &creds) >= 0) {
        sd_bus_creds_get_pid(creds, &playerPidOut);
        sd_bus_creds_unref(creds);
    }

    std::string status;
    if (getPropertyStringWithTimeout(bus, player.c_str(),
            "/org/mpris/MediaPlayer2",
            "org.mpris.MediaPlayer2.Player",
            "PlaybackStatus", status) >= 0)
        pkt.isPlaying = (status == "Playing");

    int64_t pos = 0;
    sd_bus_message* m_pos = nullptr;
    if (sd_bus_message_new_method_call(bus, &m_pos, player.c_str(),
            "/org/mpris/MediaPlayer2",
            "org.freedesktop.DBus.Properties", "Get") >= 0) {
        sd_bus_message_append(m_pos, "ss", "org.mpris.MediaPlayer2.Player", "Position");
        sd_bus_message* reply_pos = nullptr;
        sd_bus_error err_pos = SD_BUS_ERROR_NULL;
        if (sd_bus_call(bus, m_pos, 50000, &err_pos, &reply_pos) >= 0) {
            sd_bus_message_read(reply_pos, "v", "x", &pos);
            pkt.mediaPos = pos / 1000000;
            sd_bus_message_unref(reply_pos);
        } else sd_bus_error_free(&err_pos);
        sd_bus_message_unref(m_pos);
    }

    sd_bus_message* m = nullptr;
    if (sd_bus_message_new_method_call(bus, &m, player.c_str(),
            "/org/mpris/MediaPlayer2",
            "org.freedesktop.DBus.Properties", "Get") >= 0) {
        sd_bus_message_append(m, "ss", "org.mpris.MediaPlayer2.Player", "Metadata");
        sd_bus_message* reply = nullptr;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        int r = sd_bus_call(bus, m, 50000, &err, &reply);
        sd_bus_message_unref(m);
        if (r >= 0) {
            if (sd_bus_message_enter_container(reply, SD_BUS_TYPE_VARIANT, "a{sv}") >= 0) {
                if (sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY, "{sv}") >= 0) {
                    while (sd_bus_message_enter_container(reply, SD_BUS_TYPE_DICT_ENTRY, "sv") > 0) {
                        const char* key = nullptr;
                        sd_bus_message_read_basic(reply, SD_BUS_TYPE_STRING, &key);
                        if (key && (strcmp(key, "xesam:title")  == 0 ||
                                    strcmp(key, "xesam:artist") == 0 ||
                                    strcmp(key, "mpris:length") == 0 ||
                                    strcmp(key, "mpris:artUrl") == 0)) {
                            const char* contents = nullptr;
                            sd_bus_message_peek_type(reply, nullptr, &contents);
                            if (sd_bus_message_enter_container(reply, SD_BUS_TYPE_VARIANT, contents) >= 0) {
                                if (strcmp(key, "xesam:title") == 0) {
                                    char type; const char* cont = nullptr;
                                    sd_bus_message_peek_type(reply, &type, &cont);
                                    if (type == 's') { const char* val = nullptr; sd_bus_message_read_basic(reply, 's', &val); if (val) strncpy(pkt.mediaTitle, val, 39); }
                                    else sd_bus_message_skip(reply, nullptr);
                                } else if (strcmp(key, "xesam:artist") == 0) {
                                    char type; const char* cont = nullptr;
                                    sd_bus_message_peek_type(reply, &type, &cont);
                                    if (type == 'a' && cont && strcmp(cont, "s") == 0) {
                                        if (sd_bus_message_enter_container(reply, 'a', "s") >= 0) {
                                            std::string al; const char* an = nullptr;
                                            while (sd_bus_message_read_basic(reply, 's', &an) > 0) { if (!al.empty()) al += ", "; al += an; }
                                            strncpy(pkt.mediaArtist, al.c_str(), 19);
                                            sd_bus_message_exit_container(reply);
                                        }
                                    } else sd_bus_message_skip(reply, nullptr);
                                } else if (strcmp(key, "mpris:length") == 0) {
                                    char type; const char* cont = nullptr;
                                    sd_bus_message_peek_type(reply, &type, &cont);
                                    if (type == 'x') { int64_t len = 0; sd_bus_message_read_basic(reply, 'x', &len); pkt.mediaDur = len / 1000000; }
                                    else if (type == 't') { uint64_t len = 0; sd_bus_message_read_basic(reply, 't', &len); pkt.mediaDur = len / 1000000; }
                                    else sd_bus_message_skip(reply, nullptr);
                                } else if (strcmp(key, "mpris:artUrl") == 0) {
                                    char type; const char* cont = nullptr;
                                    sd_bus_message_peek_type(reply, &type, &cont);
                                    if (type == 's') { const char* val = nullptr; sd_bus_message_read_basic(reply, 's', &val); if (val) artUrlOut = val; }
                                    else sd_bus_message_skip(reply, nullptr);
                                }
                                sd_bus_message_exit_container(reply);
                            }
                        } else sd_bus_message_skip(reply, "v");
                        sd_bus_message_exit_container(reply);
                    }
                    sd_bus_message_exit_container(reply);
                }
                sd_bus_message_exit_container(reply);
            }
            sd_bus_message_unref(reply);
        } else sd_bus_error_free(&err);
    }
}
