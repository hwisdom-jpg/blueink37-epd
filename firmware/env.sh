#!/usr/bin/env bash
# 激活 ESP-IDF 编译环境（本机安装）
#
# 用法：
#   cd firmware
#   source env.sh
#   idf.py build
#
# 说明：
#   - 本机 ESP-IDF 在 /Users/hwisdom/esp/esp-idf (v5.3.2)
#   - 工具链在 ~/.espressif/tools
#   - Python 环境用 3.12（Python 3.9.6 的 importlib.metadata 有 ruamel.yaml 点号查找 bug）
export IDF_PATH="${IDF_PATH:-/Users/hwisdom/esp/esp-idf}"
export IDF_PYTHON_ENV_PATH="${IDF_PYTHON_ENV_PATH:-/Users/hwisdom/.espressif/python_env/idf5.3_py3.12_env}"
source "$IDF_PATH/export.sh"
