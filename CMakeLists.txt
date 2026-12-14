# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

set(IDF_TARGET esp32s3)
# Firmware release version. Takes precedence over `git describe`: it is the app version in the image
# (esp_app_get_description()->version) and thus the Home Assistant sw_version. Bump together with
# VERSION in main/main.c (boot banner) on every release.
set(PROJECT_VER "v1.1.0")

set(EXTRA_COMPONENT_DIRS components)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

add_compile_options(-fdiagnostics-color=always -w)

project(indicator_ha)
