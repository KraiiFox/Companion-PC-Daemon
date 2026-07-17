#!/bin/bash
# Exit immediately if a command exits with a non-zero status
set -e

echo "=========================================="
echo " Building Desk Companion Daemon...       "
echo "=========================================="

g++ -std=c++17 -Wall -Wextra -O2 \
  -o sysmonitor \
  main.cpp \
  Logging.cpp \
  ImageUtils.cpp \
  MprisMonitor.cpp \
  $(pkg-config --cflags --libs libusb-1.0 libcurl gdk-pixbuf-2.0 libsystemd) \
  -pthread

echo "------------------------------------------"
echo " Build successful! Created binary: ./sysmonitor"
echo "=========================================="
