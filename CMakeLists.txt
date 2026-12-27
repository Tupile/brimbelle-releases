# Top-level ESP-IDF project file for Brimbelle.
cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(brimbelle)

# Inherited from Bugne: at -O2, GCC raises two false positives in the vendored
# sendspin-cpp (maybe-uninitialized on a std::optional, dangling-reference on an
# ArduinoJson view). Keep the warnings but do not fail the build on them.
idf_build_set_property(COMPILE_OPTIONS "-Wno-error=maybe-uninitialized" APPEND)
idf_build_set_property(COMPILE_OPTIONS "-Wno-error=dangling-reference" APPEND)
