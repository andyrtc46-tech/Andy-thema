cmake_minimum_required(VERSION 3.18)
project(obs_srtla_jni C)

add_library(srtla SHARED srtla_jni.c)
target_compile_options(srtla PRIVATE -Wall -Wextra -O2)
target_link_libraries(srtla PRIVATE log)
