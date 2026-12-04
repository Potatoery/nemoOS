# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
cmake_minimum_required(VERSION 3.16)
project(NemoCPSPass)

# LLVM 22 and newer require C++17.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(LLVM REQUIRED CONFIG)
list(APPEND CMAKE_MODULE_PATH "${LLVM_CMAKE_DIR}")
include(AddLLVM)

add_definitions(${LLVM_DEFINITIONS})
include_directories(
  ${LLVM_INCLUDE_DIRS}
  include
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include
)

# The pass is a plugin for LLVM's new pass manager.
add_llvm_pass_plugin(NemoCPSPass
  NemoCPSPass.cpp
)
