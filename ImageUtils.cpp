#include "ImageUtils.h"
#include "Globals.h"
#include "Logging.h"
#include <curl/curl.h>
#include <gdk-pixbuf/gdk-pixbuf-loader.h>
#include <algorithm>
#include <unistd.h>
#include <cstring>
#include <thread>
#include <dirent.h>

struct MemoryStruct { char* memory; size_t size; };

static size_t WriteMemoryCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t realsize = size * nmemb;
    MemoryStruct* mem = (MemoryStruct*)userp;
    char* ptr = (char*)realloc(mem->memory, mem->size + realsize + 1);
    if (!ptr) return 0;
    mem->memory = ptr;
    memcpy(&(mem->memory[mem->size]), contents, realsize);
    mem->size += realsize;
    mem->memory[mem->size] = 0;
    return realsize;
}

std::vector<uint8_t> downloadUrl(const std::string& url, long timeout_s) {
    CURL* curl_handle = curl_easy_init();
    std::vector<uint8_t> out;
    if (!curl_handle) {
        LOG_ERROR("curl_easy_init() failed");
        return out;
    }
    MemoryStruct chunk;
    chunk.memory = (char*)malloc(1);
    chunk.size   = 0;

    curl_easy_setopt(curl_handle, CURLOPT_URL,           url.c_str());
    curl_easy_setopt(curl_handle, CURLOPT_WRITEFUNCTION, WriteMemoryCallback);
    curl_easy_setopt(curl_handle, CURLOPT_WRITEDATA,     (void*)&chunk);
    curl_easy_setopt(curl_handle, CURLOPT_USERAGENT,     "desk-companion/1.0");
    curl_easy_setopt(curl_handle, CURLOPT_TIMEOUT,       timeout_s > 0 ? timeout_s : 3L);
    curl_easy_setopt(curl_handle, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl_handle, CURLOPT_SSL_VERIFYPEER, 1L);

    CURLcode res = curl_easy_perform(curl_handle);
    if (res != CURLE_OK) {
        LOG_WARN("curl failed for " + url + ": " + curl_easy_strerror(res));
    } else {
        long http_code = 0;
        curl_easy_getinfo(curl_handle, CURLINFO_RESPONSE_CODE, &http_code);
        LOG_DEBUG("curl OK: " + url + " [" + std::to_string(http_code) + "] " +
                  std::to_string(chunk.size) + " bytes");
        out.assign((uint8_t*)chunk.memory, (uint8_t*)chunk.memory + chunk.size);
    }
    curl_easy_cleanup(curl_handle);
    free(chunk.memory);
    return out;
}

GdkPixbuf* loadFromMemory(const std::vector<uint8_t>& data) {
    if (data.empty()) return nullptr;
    GdkPixbufLoader* loader = gdk_pixbuf_loader_new();
    if (!loader) return nullptr;
    if (gdk_pixbuf_loader_write(loader, data.data(), data.size(), nullptr)) {
        gdk_pixbuf_loader_close(loader, nullptr);
        GdkPixbuf* pixbuf = gdk_pixbuf_loader_get_pixbuf(loader);
        if (pixbuf) { g_object_ref(pixbuf); g_object_unref(loader); return pixbuf; }
    }
    g_object_unref(loader);
    return nullptr;
}

GdkPixbuf* loadFromFile(const std::string& path) {
    GError* err = nullptr;
    GdkPixbuf* pb = gdk_pixbuf_new_from_file(path.c_str(), &err);
    if (!pb && err) {
        LOG_WARN("GdkPixbuf load failed for " + path + ": " + err->message);
        g_error_free(err);
    }
    return pb;
}

GdkPixbuf* cropAndScale(GdkPixbuf* pixbuf, int targetW, int targetH) {
    int w = gdk_pixbuf_get_width(pixbuf), h = gdk_pixbuf_get_height(pixbuf);
    int min_dim = std::min(w, h);
    GdkPixbuf* cropped = gdk_pixbuf_new_subpixbuf(pixbuf,
                (w - min_dim) / 2, (h - min_dim) / 2, min_dim, min_dim);
    if (!cropped) return nullptr;
    GdkPixbuf* scaled = gdk_pixbuf_scale_simple(cropped, targetW, targetH, GDK_INTERP_BILINEAR);
    g_object_unref(cropped);
    return scaled;
}

std::vector<uint8_t> ditherTo1Bit(GdkPixbuf* pixbuf) {
    int w = 48, h = 48;
    int channels  = gdk_pixbuf_get_n_channels(pixbuf);
    int rowstride = gdk_pixbuf_get_rowstride(pixbuf);
    guchar* pixels = gdk_pixbuf_get_pixels(pixbuf);

    std::vector<std::vector<float>> gray(h, std::vector<float>(w));
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            guchar* p = pixels + y * rowstride + x * channels;
            gray[y][x] = 0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2];
        }

    std::vector<uint8_t> outBytes(288, 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float op = gray[y][x], np = (op > 127.0f) ? 255.0f : 0.0f;
            if (np > 127.0f) {
                int bi = (y * w + x) / 8, bit = 7 - ((y * w + x) % 8);
                outBytes[bi] |= (1 << bit);
            }
            float err = op - np;
            if (x + 1 < w)   gray[y][x + 1]     += err * 7.0f / 16.0f;
            if (y + 1 < h) {
                if (x > 0) gray[y + 1][x - 1] += err * 3.0f / 16.0f;
                gray[y + 1][x]               += err * 5.0f / 16.0f;
                if (x + 1 < w) gray[y + 1][x + 1] += err * 1.0f / 16.0f;
            }
        }
    return outBytes;
}

std::vector<uint8_t> ditherTo1BitInverted16(GdkPixbuf* pixbuf) {
    GdkPixbuf* src = pixbuf;
    bool needUnref = false;
    if (gdk_pixbuf_get_width(pixbuf) != 16 || gdk_pixbuf_get_height(pixbuf) != 16) {
        src = gdk_pixbuf_scale_simple(pixbuf, 16, 16, GDK_INTERP_BILINEAR);
        needUnref = true;
    }
    int channels  = gdk_pixbuf_get_n_channels(src);
    int rowstride = gdk_pixbuf_get_rowstride(src);
    guchar* pixels = gdk_pixbuf_get_pixels(src);

    std::vector<std::vector<float>> gray(16, std::vector<float>(16));
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) {
            guchar* p = pixels + y * rowstride + x * channels;
            float alpha = (channels >= 4) ? p[3] / 255.0f : 1.0f;
            float lum   = 0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2];
            gray[y][x] = lum * alpha + 255.0f * (1.0f - alpha);
        }

    std::vector<uint8_t> outBytes(32, 0);
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) {
            float op = gray[y][x];
            float np = (op < 128.0f) ? 0.0f : 255.0f;
            if (np < 128.0f) {
                int bi = (y * 16 + x) / 8, bit = 7 - ((y * 16 + x) % 8);
                outBytes[bi] |= (1 << bit);
            }
            float err = op - np;
            if (x + 1 < 16)   gray[y][x + 1]      += err * 7.0f / 16.0f;
            if (y + 1 < 16) {
                if (x > 0) gray[y + 1][x - 1]      += err * 3.0f / 16.0f;
                gray[y + 1][x]                     += err * 5.0f / 16.0f;
                if (x + 1 < 16) gray[y + 1][x + 1] += err * 1.0f / 16.0f;
            }
        }
    if (needUnref) g_object_unref(src);
    return outBytes;
}

static pid_t findPidWithFile(const std::string& relativePath) {
    DIR* dir = opendir("/proc");
    if (!dir) return 0;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        // Only check directories with numeric names (PIDs)
        char* endptr;
        long pid = strtol(entry->d_name, &endptr, 10);
        if (*endptr == '\0') {
            std::string testPath = "/proc/" + std::string(entry->d_name) + "/root" + relativePath;
            if (access(testPath.c_str(), F_OK) == 0) {
                closedir(dir);
                return (pid_t)pid;
            }
        }
    }
    closedir(dir);
    return 0;
}

void fetchArtAsync(const std::string& url, pid_t playerPid) {
    LOG_INFO("Fetching album art: " + url);

    // For local file:// URLs (e.g. Chrome's /tmp files), read the raw bytes
    // synchronously right now before the file gets deleted by the host app.
    // The heavy GdkPixbuf decoding and dithering still happens in the thread.
    std::vector<uint8_t> preloadedBytes;
    bool isLocalFile = (url.rfind("file://", 0) == 0);

    if (isLocalFile) {
        std::string path = url.substr(7), decoded;
        for (size_t i = 0; i < path.size(); i++) {
            if (path[i] == '%' && i + 2 < path.size()) {
                try { int hex = std::stoi(path.substr(i + 1, 2), nullptr, 16);
                      decoded += (char)hex; i += 2; }
                catch(...) { decoded += path[i]; }
            } else decoded += path[i];
        }
        LOG_DEBUG("Art local path: " + decoded);

        // Read bytes immediately so we don't lose the file to a race condition
        FILE* f = fopen(decoded.c_str(), "rb");
        if (!f) {
            if (playerPid > 0) {
                std::string procPath = "/proc/" + std::to_string(playerPid) + "/root" + decoded;
                f = fopen(procPath.c_str(), "rb");
            }
            if (!f) {
                pid_t foundPid = findPidWithFile(decoded);
                if (foundPid > 0) {
                    std::string procPath = "/proc/" + std::to_string(foundPid) + "/root" + decoded;
                    LOG_DEBUG("Found namespace containing file under PID: " + std::to_string(foundPid));
                    f = fopen(procPath.c_str(), "rb");
                }
            }
        }

        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            rewind(f);
            if (sz > 0) {
                preloadedBytes.resize(sz);
                if (fread(preloadedBytes.data(), 1, sz, f) != (size_t)sz)
                    preloadedBytes.clear();
            }
            fclose(f);
            if (preloadedBytes.empty())
                LOG_WARN("Read 0 bytes from local art file: " + decoded);
        } else {
            LOG_WARN("Could not open local art file: " + decoded + " (tried directly, via player PID, and via all user process namespaces)");
        }
    }

    std::thread([url, isLocalFile, preloadedBytes]() {
        GdkPixbuf* pixbuf = nullptr;

        if (isLocalFile) {
            // Decode from the bytes we already read synchronously
            if (!preloadedBytes.empty())
                pixbuf = loadFromMemory(preloadedBytes);
        } else if (url.rfind("http", 0) == 0) {
            auto data = downloadUrl(url, 8);
            pixbuf = loadFromMemory(data);
        }

        std::vector<uint8_t> art_bytes(288, 0);
        if (pixbuf) {
            GdkPixbuf* scaled = cropAndScale(pixbuf, 48, 48);
            if (scaled) {
                art_bytes = ditherTo1Bit(scaled);
                g_object_unref(scaled);
                LOG_INFO("Album art processed OK");
            } else LOG_WARN("cropAndScale returned null");
            g_object_unref(pixbuf);
        } else {
            LOG_WARN("No pixbuf for art URL: " + url);
        }

        stateMutex.lock();
        memcpy(globalState.artBytes, art_bytes.data(), 288);
        stateMutex.unlock();
        artJustChanged = true;
    }).detach();
}

static bool fileExists(const std::string& p) { return access(p.c_str(), F_OK) == 0; }

std::string findIconPath(const std::string& name) {
    if (name.empty()) return "";

    if (name[0] == '/') {
        if (fileExists(name)) { LOG_DEBUG("Icon: direct path " + name); return name; }
        return "";
    }

    const char* home_c = getenv("HOME");
    std::string h = home_c ? home_c : "";

    std::vector<std::string> tryNames = {name};
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    if (lower != name) tryNames.push_back(lower);

    std::vector<std::string> themes = {"hicolor", "Papirus", "Papirus-Dark",
                                       "Adwaita", "breeze", "gnome", "hicolor"};
    std::vector<int> sizes = {48, 64, 32, 128, 256, 24, 16};
    std::vector<std::string> exts = {".png", ".svg", ".xpm"};

    std::vector<std::string> candidates;
    for (const auto& iconName : tryNames) {
        for (const auto& theme : themes) {
            for (int sz : sizes) {
                std::string sstr = std::to_string(sz) + "x" + std::to_string(sz);
                for (const auto& ext : exts) {
                    if (!h.empty())
                        candidates.push_back(h + "/.local/share/icons/" + theme + "/" + sstr + "/apps/" + iconName + ext);
                    candidates.push_back("/usr/share/icons/" + theme + "/" + sstr + "/apps/" + iconName + ext);
                }
            }
            for (const auto& ext : exts) {
                if (!h.empty())
                    candidates.push_back(h + "/.local/share/icons/" + theme + "/scalable/apps/" + iconName + ext);
                candidates.push_back("/usr/share/icons/" + theme + "/scalable/apps/" + iconName + ext);
            }
        }
        candidates.push_back("/usr/share/pixmaps/" + iconName + ".png");
        candidates.push_back("/usr/share/pixmaps/" + iconName + ".svg");
        candidates.push_back("/usr/share/pixmaps/" + iconName + ".xpm");
        candidates.push_back("/usr/share/" + iconName + "/" + iconName + ".png");
    }

    for (const auto& p : candidates) {
        if (fileExists(p)) {
            LOG_INFO("Icon found: " + p + " for \"" + name + "\"");
            return p;
        }
    }
    LOG_WARN("Icon not found for \"" + name + "\" (tried " + std::to_string(candidates.size()) + " paths)");
    return "";
}

void fetchIconAsync(const std::string& iconName, const std::string& appName) {
    LOG_INFO("fetchIconAsync: icon=\"" + iconName + "\" app=\"" + appName + "\"");
    std::thread([iconName, appName]() {
        std::string path = findIconPath(iconName);
        if (path.empty()) path = findIconPath(appName);

        std::vector<uint8_t> iconBytes(32, 0);
        if (!path.empty()) {
            GdkPixbuf* pixbuf = loadFromFile(path);
            if (pixbuf) {
                iconBytes = ditherTo1BitInverted16(pixbuf);
                g_object_unref(pixbuf);
                LOG_INFO("Icon bitmap ready for \"" + appName + "\" from " + path);
            } else {
                LOG_WARN("GdkPixbuf failed to load icon: " + path);
            }
        }

        stateMutex.lock();
        memcpy(globalState.notifIconBytes, iconBytes.data(), 32);
        stateMutex.unlock();
    }).detach();
}
