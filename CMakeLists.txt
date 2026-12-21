cmake_minimum_required(VERSION 3.16)

# Проект самодостаточен: нужный компонент shared лежит в components/shared
# (стандартный путь IDF — PROJECT_DIR/components), внешние каталоги не нужны.
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ESP32_WEB_PLC)
