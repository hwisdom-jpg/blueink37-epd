cmake_minimum_required(VERSION 3.16)

# wolfSSH / wolfSSL 使用托管组件自带的 user_settings.h
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DWOLFSSL_USER_SETTINGS")

# 固件版本（/api/ota/info、esp_app_desc 显示）
set(PROJECT_VER "1.1.1")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(epd_ssh_push)
