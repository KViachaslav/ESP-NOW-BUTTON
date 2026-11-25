# ESP-IDF проект «Quiz Receiver» (ESP32-C3): ESP-NOW -> кто нажал первым.
# Отдельный проект: существующий receiver/ (ESP32-S3 + USB HID) не изменяется.
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(quiz_receiver)
