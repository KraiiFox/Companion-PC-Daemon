#include <iostream>
#include <string>
#include <chrono>
#include <thread>
#include <cstring>
#include <mutex>
#include <fstream>
#include <sstream>
#include <vector>
#include <cmath>
#include <atomic>
#include <algorithm>
#include <ctime>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <libusb-1.0/libusb.h>
#include <systemd/sd-bus.h>
#include <curl/curl.h>

#include "UnifiedPacket.h"
#include "Globals.h"
#include "Logging.h"
#include "ImageUtils.h"
#include "MprisMonitor.h"

// Instantiate globals
UnifiedPacket globalState{};
std::mutex stateMutex;
std::atomic<bool> artJustChanged(false);

std::atomic<bool> tcpRunning(false);
int activeClientSocket = -1;

// Local helper for running shell queries (e.g. nvidia-smi, pactl)
static std::string exec(const char* cmd) {
    char buffer[128];
    std::string result;
    FILE* pipe = popen(cmd, "r");
    if (!pipe) return "";
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) result += buffer;
    pclose(pipe);
    if (!result.empty() && result.back() == '\n') result.pop_back();
    return result;
}

// Local helper for extracting JSON string properties
static std::string jsonExtractString(const std::string& json, const std::string& key) {
    std::string search = "\"" + key + "\"";
    size_t pos = json.find(search);
    if (pos == std::string::npos) return "";
    pos += search.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':')) pos++;
    if (pos >= json.size() || json[pos] != '"') return "";
    pos++;
    size_t end = json.find('"', pos);
    if (end == std::string::npos) return "";
    return json.substr(pos, end - pos);
}

// ---------------------------------------------------------
// BACKGROUND THREADS
// ---------------------------------------------------------
void listenNotifications() {
    LOG_INFO("Notification listener starting...");
    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0) {
        LOG_ERROR("Failed to open D-Bus for notification monitoring");
        return;
    }
    sd_bus_message* m = nullptr;
    sd_bus_message_new_method_call(bus, &m, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus.Monitoring", "BecomeMonitor");
    sd_bus_message_open_container(m, SD_BUS_TYPE_ARRAY, "s");
    sd_bus_message_append(m, "s",
        "type='method_call',interface='org.freedesktop.Notifications',member='Notify'");
    sd_bus_message_close_container(m);
    sd_bus_message_append(m, "u", 0);
    sd_bus_error err = SD_BUS_ERROR_NULL;
    if (sd_bus_call(bus, m, 0, &err, nullptr) < 0) {
        LOG_ERROR("BecomeMonitor failed: " + std::string(err.message ? err.message : "unknown"));
        sd_bus_error_free(&err); sd_bus_message_unref(m); sd_bus_unref(bus); return;
    }
    sd_bus_message_unref(m);
    LOG_INFO("Notification monitor active (D-Bus monitor)");

    while (true) {
        sd_bus_message* reply = nullptr;
        int r = sd_bus_process(bus, &reply);
        if (r < 0) { LOG_ERROR("sd_bus_process error"); break; }
        if (r == 0) { sd_bus_wait(bus, (uint64_t)-1); continue; }
        if (reply) {
            const char* app = nullptr, *icon = nullptr, *summary = nullptr, *body = nullptr;
            uint32_t id = 0;
            if (sd_bus_message_read(reply, "susss", &app, &id, &icon, &summary, &body) >= 0
                && app && summary) {
                std::string appStr  = app     ? app     : "";
                std::string iconStr = icon    ? icon    : "";
                std::string sumStr  = summary ? summary : "";
                std::string bodyStr = body    ? body    : "";

                LOG_INFO("Notif: app=\"" + appStr + "\" icon=\"" + iconStr +
                         "\" summary=\"" + sumStr + "\"" +
                         (bodyStr.empty() ? "" : " body=\"" + bodyStr.substr(0, 40) + "\""));

                stateMutex.lock();
                strncpy(globalState.notifApp,  appStr.c_str(),  15); globalState.notifApp[15]  = 0;
                strncpy(globalState.notifText, sumStr.c_str(),  47); globalState.notifText[47] = 0;
                strncpy(globalState.notifBody, bodyStr.c_str(), 63); globalState.notifBody[63] = 0;
                memset(globalState.notifIconBytes, 0, 32);
                stateMutex.unlock();

                fetchIconAsync(iconStr, appStr);
            }
            sd_bus_message_unref(reply);
        }
    }
    sd_bus_unref(bus);
}

void gatherSystemMetrics() {
    LOG_INFO("Metrics thread started");
    while (true) {
        float cpuTemp = 0.0f, ramPct = 0.0f, vramPct = 0.0f;
        uint8_t vol = 0;

        // CPU usage from /proc/stat
        static uint64_t prevIdle = 0, prevTotal = 0;
        uint8_t cpuUsagePct = 0;
        {
            std::ifstream statFile("/proc/stat");
            if (statFile.is_open()) {
                std::string cpu;
                uint64_t user, nice, system, idle, iowait, irq, softirq;
                statFile >> cpu >> user >> nice >> system >> idle >> iowait >> irq >> softirq;
                uint64_t idleAll  = idle + iowait;
                uint64_t total    = user + nice + system + idle + iowait + irq + softirq;
                uint64_t diffIdle  = idleAll - prevIdle;
                uint64_t diffTotal = total - prevTotal;
                if (diffTotal > 0 && prevTotal > 0)
                    cpuUsagePct = (uint8_t)(100 * (diffTotal - diffIdle) / diffTotal);
                prevIdle  = idleAll;
                prevTotal = total;
            }
        }

        // CPU temperature
        std::ifstream tFile("/sys/class/thermal/thermal_zone0/temp");
        if (tFile.is_open()) { long r; tFile >> r; cpuTemp = r / 1000.0f; }

        // RAM
        std::ifstream mFile("/proc/meminfo");
        if (mFile.is_open()) {
            std::string tok; long tot = 0, av = 0;
            while (mFile >> tok) {
                if      (tok == "MemTotal:")     mFile >> tot;
                else if (tok == "MemAvailable:") { mFile >> av; break; }
            }
            if (tot > 0) ramPct = 100.0f * (tot - av) / tot;
        }

        // VRAM
        std::string vrm = exec("nvidia-smi --query-gpu=memory.used,memory.total --format=csv,noheader,nounits 2>/dev/null");
        size_t comma = vrm.find(',');
        if (comma != std::string::npos) {
            try {
                float used  = std::stof(vrm.substr(0, comma));
                float total = std::stof(vrm.substr(comma + 1));
                if (total > 0) vramPct = (used / total) * 100.0f;
            } catch(...) {}
        }

        // Volume
        std::string volStr = exec("pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null");
        size_t pctPos = volStr.find("/ ");
        if (pctPos != std::string::npos) {
            pctPos += 2;
            size_t pctEnd = volStr.find('%', pctPos);
            if (pctEnd != std::string::npos) {
                try { vol = (uint8_t)std::min(100, std::stoi(volStr.substr(pctPos, pctEnd - pctPos))); }
                catch(...) {}
            }
        }

        stateMutex.lock();
        globalState.cpuTemp     = cpuTemp;
        globalState.ramPercent  = ramPct;
        globalState.vramPercent = vramPct;
        globalState.volume      = vol;
        globalState.cpuUsage    = cpuUsagePct;
        stateMutex.unlock();

        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }
}

void fetchWeatherLoop() {
    LOG_INFO("Weather thread started. Initial delay 5 s...");
    std::this_thread::sleep_for(std::chrono::seconds(5));

    while (true) {
        LOG_INFO("Fetching weather from wttr.in (libcurl)...");
        auto rawData = downloadUrl("https://wttr.in/?format=j1", 15);

        if (rawData.empty()) {
            LOG_WARN("Weather: empty response. Will retry in 10 min.");
        } else {
            std::string json(rawData.begin(), rawData.end());
            LOG_DEBUG("Weather JSON length: " + std::to_string(json.size()) + " bytes");

            std::string tempStr = jsonExtractString(json, "temp_C");
            std::string codeStr = jsonExtractString(json, "weatherCode");

            LOG_INFO("Weather parsed: temp_C=\"" + tempStr + "\" weatherCode=\"" + codeStr + "\"");

            if (!tempStr.empty() && !codeStr.empty()) {
                try {
                    int tempVal = std::stoi(tempStr);
                    int wcode   = std::stoi(codeStr);

                    uint8_t wc;
                    if (wcode == 113)                                wc = 0; // Clear
                    else if (wcode <= 119)                           wc = 1; // Partly cloudy
                    else if (wcode <= 122)                           wc = 2; // Cloudy
                    else if (wcode >= 200 && wcode <= 232)           wc = 5; // Thunderstorm
                    else if ((wcode >= 179 && wcode <= 227) ||
                              wcode == 329 || wcode == 332 ||
                              wcode == 335 || wcode == 338 ||
                              wcode == 368 || wcode == 371 ||
                              wcode == 374 || wcode == 377)          wc = 4; // Snowy
                    else                                             wc = 3; // Rainy

                    stateMutex.lock();
                    globalState.weatherTemp = (int8_t)std::max(-128, std::min(127, tempVal));
                    globalState.weatherCode = wc;
                    stateMutex.unlock();
                    LOG_INFO("Weather updated: " + std::to_string(tempVal) + "°C code=" + std::to_string(wc));
                } catch(const std::exception& e) {
                    LOG_ERROR("Weather parse exception: " + std::string(e.what()));
                }
            } else {
                LOG_WARN("Weather: could not extract temp_C or weatherCode from JSON");
            }
        }
        std::this_thread::sleep_for(std::chrono::minutes(10));
    }
}

static void setVolumeAsync(int delta_pct) {
    stateMutex.lock();
    int newVol = (int)globalState.volume + delta_pct;
    newVol = std::max(0, std::min(100, newVol));
    globalState.volume = (uint8_t)newVol;
    stateMutex.unlock();
    LOG_INFO("Volume: optimistic=" + std::to_string(newVol) + "%");

    std::string cmd = std::string("pactl set-sink-volume @DEFAULT_SINK@ ") +
                      (delta_pct > 0 ? "+" : "") + std::to_string(delta_pct) + "% 2>/dev/null";
    std::thread([cmd]() { system(cmd.c_str()); }).detach();
}

struct WavHeader {
    char riff[4] = {'R', 'I', 'F', 'F'};
    uint32_t overall_size;
    char wave[4] = {'W', 'A', 'V', 'E'};
    char fmt_chunk_marker[4] = {'f', 'm', 't', ' '};
    uint32_t length_of_fmt = 16;
    uint16_t format_type = 1; // PCM
    uint16_t channels = 1;    // Mono
    uint32_t sample_rate = 16000;
    uint32_t byterate = 16000 * 2;
    uint16_t block_align = 2;
    uint16_t bits_per_sample = 16;
    char data_chunk_header[4] = {'d', 'a', 't', 'a'};
    uint32_t data_size;
};

void saveWavFile(const std::string& path, const std::vector<uint8_t>& pcmData) {
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        LOG_ERROR("Failed to open WAV file for saving debugging copy");
        return;
    }
    WavHeader header;
    header.data_size = pcmData.size();
    header.overall_size = pcmData.size() + 36;
    
    out.write((const char*)&header, sizeof(WavHeader));
    out.write((const char*)pcmData.data(), pcmData.size());
    out.close();
    LOG_INFO("Saved diagnostic audio copy to: " + path);
}

void processRecordedVoice(std::vector<uint8_t> audioData) {
    if (audioData.empty()) {
        LOG_WARN("processRecordedVoice: No audio data captured");
        return;
    }
    
    // Save a standard playable WAV copy in the workspace for debugging
    saveWavFile("/home/kraii/Documents/sysmonitor/companion_voice.wav", audioData);
    
    // 1. Write the audio data to a temporary file
    std::string tempFile = "/tmp/companion_voice.raw";
    FILE* f = fopen(tempFile.c_str(), "wb");
    if (!f) {
        LOG_ERROR("Failed to open temporary file for writing audio");
        return;
    }
    fwrite(audioData.data(), 1, audioData.size(), f);
    fclose(f);
    
    // 2. Execute the python helper script and parse stdout
    std::string cmd = "/home/kraii/Documents/assistant/venv/bin/python /home/kraii/Documents/sysmonitor/send_audio.py " + tempFile;
    LOG_INFO("Running assistant voice processor: " + cmd);
    
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) {
        LOG_ERROR("Failed to open pipe for assistant helper");
        return;
    }
    
    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        std::string line(buffer);
        line.erase(line.find_last_not_of(" \t\n\r") + 1);
        LOG_INFO("Assistant voice process: " + line);
        
        if (line.rfind("STATUS:", 0) == 0) {
            std::string status = line.substr(7);
            stateMutex.lock();
            strncpy(globalState.notifApp, "Assistant", 15);
            globalState.notifApp[15] = '\0';
            strncpy(globalState.notifText, status.c_str(), 47);
            globalState.notifText[47] = '\0';
            memset(globalState.notifBody, 0, sizeof(globalState.notifBody));
            stateMutex.unlock();
        } else if (line.rfind("PERMISSION_REQUEST:", 0) == 0) {
            std::string sub = line.substr(19);
            size_t colon = sub.find(':');
            if (colon != std::string::npos) {
                std::string tool = sub.substr(0, colon);
                std::string args = sub.substr(colon + 1);
                stateMutex.lock();
                strncpy(globalState.notifApp, "Assistant", 15);
                globalState.notifApp[15] = '\0';
                strncpy(globalState.notifText, "Ask Permission", 47);
                globalState.notifText[47] = '\0';
                std::string body = "Allow " + tool + "?\n" + args;
                strncpy(globalState.notifBody, body.c_str(), sizeof(globalState.notifBody) - 1);
                globalState.notifBody[sizeof(globalState.notifBody) - 1] = '\0';
                stateMutex.unlock();
            }
        } else if (line.rfind("RESPONSE:", 0) == 0) {
            std::string response = line.substr(9);
            
            // Accumulate all remaining pipe data verbatim
            std::string rest = "";
            char lineBuf[4096];
            while (fgets(lineBuf, sizeof(lineBuf), pipe) != nullptr) {
                rest += lineBuf;
            }
            
            if (!rest.empty()) {
                response += "\n" + rest;
            }
            
            // Remove trailing whitespace/newlines
            response.erase(response.find_last_not_of(" \t\n\r") + 1);
            LOG_INFO("Full accumulated assistant response:\n" + response);
            
            stateMutex.lock();
            strncpy(globalState.notifApp, "Assistant", 15);
            globalState.notifApp[15] = '\0';
            strncpy(globalState.notifText, "Response", 47);
            globalState.notifText[47] = '\0';
            strncpy(globalState.notifBody, response.c_str(), sizeof(globalState.notifBody) - 1);
            globalState.notifBody[sizeof(globalState.notifBody) - 1] = '\0';
            stateMutex.unlock();
        }
    }
    pclose(pipe);
    unlink(tempFile.c_str());
}

void processIncomingPacket(uint8_t type, const uint8_t* payload, uint16_t length, std::vector<uint8_t>& recordedAudioData) {
    if (type == 1) { // Command
        std::string cmd((const char*)payload, length);
        cmd.erase(cmd.find_last_not_of(" \t\n\r") + 1);
        
        if (cmd == "RECS") {
            LOG_INFO("Voice recording started by device");
            recordedAudioData.clear();
            stateMutex.lock();
            strncpy(globalState.notifApp, "Assistant", 15);
            globalState.notifApp[15] = '\0';
            strncpy(globalState.notifText, "Listening...", 47);
            globalState.notifText[47] = '\0';
            memset(globalState.notifBody, 0, sizeof(globalState.notifBody));
            stateMutex.unlock();
        } else if (cmd == "RECE") {
            LOG_INFO("Voice recording finished. Samples captured: " + std::to_string(recordedAudioData.size() / 2));
            std::thread(processRecordedVoice, recordedAudioData).detach();
        } else {
            LOG_INFO("Cmd received: \"" + cmd + "\"");
            if (cmd.find("ALLOW") != std::string::npos || cmd.find("DENY") != std::string::npos) {
                std::ofstream out("/tmp/companion_permission.txt");
                if (out) {
                    out << cmd << std::endl;
                    out.close();
                    LOG_INFO("Wrote user permission response: " + cmd);
                }
            }
            else if (cmd.find("NEXT")     != std::string::npos) fireMprisCommandAsync("Next");
            else if (cmd.find("PREV")     != std::string::npos) fireMprisCommandAsync("Previous");
            else if (cmd.find("TOGGLE")   != std::string::npos) fireMprisCommandAsync("PlayPause");
            else if (cmd.find("VOL_UP")   != std::string::npos) setVolumeAsync(+5);
            else if (cmd.find("VOL_DOWN") != std::string::npos) setVolumeAsync(-5);
        }
    } else if (type == 2) { // Audio Data
        recordedAudioData.insert(recordedAudioData.end(), payload, payload + length);
    }
}

void usbListenerThread(libusb_device_handle* dev_handle, std::atomic<bool>& shouldRun) {
    LOG_INFO("USB listener thread started");
    uint8_t inBuffer[2048];
    std::vector<uint8_t> rxBuffer;
    std::vector<uint8_t> recordedAudioData;

    while (shouldRun) {
        int read_bytes = 0;
        int status = libusb_bulk_transfer(dev_handle, 0x81, inBuffer, sizeof(inBuffer), &read_bytes, 500);
        if (status == 0 && read_bytes > 0) {
            rxBuffer.insert(rxBuffer.end(), inBuffer, inBuffer + read_bytes);
            
            size_t i = 0;
            while (i < rxBuffer.size()) {
                if (i + 1 < rxBuffer.size() && rxBuffer[i] == '$' && rxBuffer[i + 1] == '$') {
                    if (rxBuffer.size() - i < 6) {
                        break;
                    }
                    
                    uint8_t type = rxBuffer[i + 2];
                    uint16_t length = rxBuffer[i + 4] | (rxBuffer[i + 5] << 8);
                    
                    bool isValid = (type == 1 && length > 0 && length < 64) ||
                                   (type == 2 && length > 0 && length <= 512);
                    
                    if (!isValid) {
                        i++;
                        continue;
                    }
                    
                    if (rxBuffer.size() - i - 6 < length) {
                        break;
                    }
                    
                    processIncomingPacket(type, rxBuffer.data() + i + 6, length, recordedAudioData);
                    i += 6 + length;
                } else {
                    i++;
                }
            }
            if (i > 0) {
                rxBuffer.erase(rxBuffer.begin(), rxBuffer.begin() + std::min(i, rxBuffer.size()));
            }
        } else if (status == LIBUSB_ERROR_NO_DEVICE || status == LIBUSB_ERROR_IO) {
            LOG_WARN("USB listener: device gone (status=" + std::to_string(status) + ")");
            shouldRun = false;
            break;
        }
    }
    LOG_INFO("USB listener thread exiting");
}

void tcpClientThread(std::string ip) {
    LOG_INFO("TCP Client thread started targeting: " + ip);
    uint8_t inBuffer[2048];
    std::vector<uint8_t> rxBuffer;
    std::vector<uint8_t> recordedAudioData;
    
    while (true) {
        if (!tcpRunning) {
            int sock = socket(AF_INET, SOCK_STREAM, 0);
            if (sock < 0) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }
            
            // Set 1-second timeout on receive so blocking recv doesn't hang forever
            struct timeval tv;
            tv.tv_sec = 1;
            tv.tv_usec = 0;
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            
            struct sockaddr_in serv_addr;
            serv_addr.sin_family = AF_INET;
            serv_addr.sin_port = htons(9999);
            
            if (inet_pton(AF_INET, ip.c_str(), &serv_addr.sin_addr) <= 0) {
                LOG_ERROR("Invalid IP address: " + ip);
                close(sock);
                std::this_thread::sleep_for(std::chrono::seconds(5));
                continue;
            }
            
            if (connect(sock, (struct sockaddr*)&serv_addr, sizeof(serv_addr)) >= 0) {
                activeClientSocket = sock;
                tcpRunning = true;
                LOG_INFO("Wi-Fi TCP connected to ESP32!");
                
                rxBuffer.clear();
                recordedAudioData.clear();
                
                while (tcpRunning) {
                    int read_bytes = recv(activeClientSocket, inBuffer, sizeof(inBuffer), 0);
                    if (read_bytes > 0) {
                        rxBuffer.insert(rxBuffer.end(), inBuffer, inBuffer + read_bytes);
                        
                        size_t i = 0;
                        while (i < rxBuffer.size()) {
                            if (i + 1 < rxBuffer.size() && rxBuffer[i] == '$' && rxBuffer[i + 1] == '$') {
                                if (rxBuffer.size() - i < 6) {
                                    break;
                                }
                                
                                uint8_t type = rxBuffer[i + 2];
                                uint16_t length = rxBuffer[i + 4] | (rxBuffer[i + 5] << 8);
                                
                                bool isValid = (type == 1 && length > 0 && length < 64) ||
                                               (type == 2 && length > 0 && length <= 512);
                                
                                if (!isValid) {
                                    i++;
                                    continue;
                                }
                                
                                if (rxBuffer.size() - i - 6 < length) {
                                    break;
                                }
                                
                                processIncomingPacket(type, rxBuffer.data() + i + 6, length, recordedAudioData);
                                i += 6 + length;
                            } else {
                                i++;
                            }
                        }
                        if (i > 0) {
                            rxBuffer.erase(rxBuffer.begin(), rxBuffer.begin() + std::min(i, rxBuffer.size()));
                        }
                    } else if (read_bytes == 0) {
                        LOG_WARN("TCP connection closed by ESP32");
                        break;
                    } else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            continue;
                        }
                        LOG_WARN("TCP socket read error");
                        break;
                    }
                }
                
                close(activeClientSocket);
                activeClientSocket = -1;
                tcpRunning = false;
            } else {
                close(sock);
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
        } else {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }
}

// ---------------------------------------------------------
// MAIN
// ---------------------------------------------------------
// MAIN
// ---------------------------------------------------------
int main(int argc, char* argv[]) {
    LOG_INFO("=== Desk Companion Daemon starting ===");

    std::string esp32Ip = "";
    if (argc > 1) {
        esp32Ip = argv[1];
        LOG_INFO("Targeting Wi-Fi ESP32 at IP: " + esp32Ip);
        std::thread(tcpClientThread, esp32Ip).detach();
    }

    curl_global_init(CURL_GLOBAL_ALL);
    LOG_INFO("libcurl initialized");

    libusb_context* ctx = nullptr;
    if (libusb_init(&ctx) < 0) {
        LOG_ERROR("Failed to init libusb");
        return 1;
    }
    LOG_INFO("libusb initialized");

    std::thread t1(gatherSystemMetrics);
    std::thread t2(listenNotifications);
    std::thread t3(fetchWeatherLoop);
    t1.detach(); t2.detach(); t3.detach();

    MprisMonitor mpris;

    std::string lastArtUrl = "__INIT__";
    libusb_device_handle* dev_handle = nullptr;
    std::atomic<bool> usbRunning(false);
    std::thread readerThread;

    LOG_INFO("Awaiting connection...");

    while (true) {
        // Attempt USB connection if not connected and not running
        if (!dev_handle && !esp32Ip.empty()) {
            dev_handle = libusb_open_device_with_vid_pid(ctx, 0x303A, 0x1001);
            if (dev_handle) {
                if (libusb_kernel_driver_active(dev_handle, 0) == 1)
                    libusb_detach_kernel_driver(dev_handle, 0);
                int r = libusb_claim_interface(dev_handle, 0);
                if (r < 0) {
                    libusb_close(dev_handle);
                    dev_handle = nullptr;
                } else {
                    LOG_INFO("USB device connected — link established");
                    usbRunning = true;
                    readerThread = std::thread(usbListenerThread, dev_handle, std::ref(usbRunning));
                }
            }
        } else if (!dev_handle) {
            // USB-only mode, block until connected
            dev_handle = libusb_open_device_with_vid_pid(ctx, 0x303A, 0x1001);
            if (dev_handle) {
                if (libusb_kernel_driver_active(dev_handle, 0) == 1)
                    libusb_detach_kernel_driver(dev_handle, 0);
                int r = libusb_claim_interface(dev_handle, 0);
                if (r < 0) {
                    LOG_ERROR("Claim interface failed: " + std::string(libusb_error_name(r)));
                    libusb_close(dev_handle);
                    dev_handle = nullptr;
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    continue;
                }
                LOG_INFO("USB device connected — link established");
                usbRunning = true;
                readerThread = std::thread(usbListenerThread, dev_handle, std::ref(usbRunning));
            } else {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }
        }

        // Check if we have at least one active connection
        if (!usbRunning && !tcpRunning) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }

        stateMutex.lock();
        std::string newArtUrl;
        pid_t playerPid = 0;
        mpris.pullMetadata(globalState, newArtUrl, playerPid);
        globalState.magic = 0x59534D01;

        time_t rawtime; struct tm* timeinfo;
        time(&rawtime); timeinfo = localtime(&rawtime);
        strftime(globalState.timeStr, sizeof(globalState.timeStr), "%H:%M:%S", timeinfo);
        strftime(globalState.dateStr, sizeof(globalState.dateStr), "%a, %b %d", timeinfo);

        if (newArtUrl != lastArtUrl) { lastArtUrl = newArtUrl; fetchArtAsync(newArtUrl, playerPid); }

        globalState.artChanged = artJustChanged.exchange(false);

        UnifiedPacket pkt = globalState;
        stateMutex.unlock();

        // 1. Send over TCP if running
        if (tcpRunning && activeClientSocket >= 0) {
            int status = send(activeClientSocket, &pkt, sizeof(UnifiedPacket), MSG_NOSIGNAL);
            if (status < 0) {
                LOG_WARN("TCP write failed. Disconnecting...");
                tcpRunning = false;
                close(activeClientSocket);
                activeClientSocket = -1;
            }
        }

        // 2. Send over USB if running
        if (usbRunning && dev_handle) {
            int written = 0;
            int status = libusb_bulk_transfer(dev_handle, 0x01,
                            (unsigned char*)&pkt, sizeof(UnifiedPacket), &written, 500);

            if (status == LIBUSB_ERROR_NO_DEVICE || status == LIBUSB_ERROR_IO || !usbRunning) {
                LOG_WARN("USB write failed or device gone. Reconnecting...");
                usbRunning = false;
                if (readerThread.joinable()) readerThread.join();
                libusb_release_interface(dev_handle, 0);
                libusb_close(dev_handle);
                dev_handle = nullptr;
                lastArtUrl = "__INIT__";
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    curl_global_cleanup();
    libusb_exit(ctx);
    return 0;
}