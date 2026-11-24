# EMO-Bridge firmware — top-level CMake
# Build:  idf.py set-target esp32 && idf.py build
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(emo_bridge)

# Motion files: no image is built. The "storage" SPIFFS partition (partitions.csv)
# is formatted on first boot and filled with the stock .mot files downloaded from
# the K210's SD card (main/mot_sync.c), so no proprietary file is in this tree.
# `idf.py flash` leaves the partition alone: downloaded files survive reflashing.
