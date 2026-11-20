# 电子相册固件 · ESP-IDF v6.1 工程根（开发文档 §1.1）
# 构建：cd firmware && idf.py set-target esp32s31 && idf.py build
cmake_minimum_required(VERSION 3.22)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(album_firmware)
