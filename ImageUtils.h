#ifndef IMAGE_UTILS_H
#define IMAGE_UTILS_H

#include <vector>
#include <string>
#include <gdk-pixbuf/gdk-pixbuf.h>

std::vector<uint8_t> downloadUrl(const std::string& url, long timeout_s = 3);
GdkPixbuf* loadFromMemory(const std::vector<uint8_t>& data);
GdkPixbuf* loadFromFile(const std::string& path);
GdkPixbuf* cropAndScale(GdkPixbuf* pixbuf, int targetW = 48, int targetH = 48);
std::vector<uint8_t> ditherTo1Bit(GdkPixbuf* pixbuf);
std::vector<uint8_t> ditherTo1BitInverted16(GdkPixbuf* pixbuf);

#include <sys/types.h>

std::string findIconPath(const std::string& name);
void fetchArtAsync(const std::string& url, pid_t playerPid = 0);
void fetchIconAsync(const std::string& iconName, const std::string& appName);

#endif // IMAGE_UTILS_H
