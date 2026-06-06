# =============================================================================
# RV1126 交叉编译工具链配置文件
# 使用方式：
#   cmake .. -DCMAKE_TOOLCHAIN_FILE=../cmake/toolchain-rv1126.cmake \
#            -DCMAKE_BUILD_TYPE=Release
#
# 需要提前安装交叉编译工具链：
#   apt-get install gcc-arm-linux-gnueabihf g++-arm-linux-gnueabihf
# 或使用 Rockchip 官方 SDK 中的工具链：
#   /path/to/rv1126-sdk/prebuilts/gcc/linux-x86/arm/gcc-arm-8.3-2019.03-x86_64-arm-linux-gnueabihf/bin/
# =============================================================================

# 目标系统：Linux ARM
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR arm)

# -----------------------------------------------------------------------
# 工具链根目录 - 根据实际安装路径修改
# 使用 Rockchip 官方 SDK 工具链时，路径示例：
# set(TOOLCHAIN_ROOT "/opt/rv1126-sdk/prebuilts/gcc/linux-x86/arm/gcc-arm-8.3-2019.03-x86_64-arm-linux-gnueabihf")
# -----------------------------------------------------------------------
set(TOOLCHAIN_ROOT "/usr")
set(CROSS_COMPILE "${TOOLCHAIN_ROOT}/bin/arm-linux-gnueabihf-")

# C / C++ 编译器
set(CMAKE_C_COMPILER   "${CROSS_COMPILE}gcc")
set(CMAKE_CXX_COMPILER "${CROSS_COMPILE}g++")

# ARM 目标 sysroot（包含目标板的系统头文件和库文件）
# 实际开发时指向 RV1126 SDK 的 sysroot 目录：
#   set(CMAKE_SYSROOT "/opt/rv1126-sdk/sysroot")
set(CMAKE_SYSROOT "/usr/arm-linux-gnueabihf")

# 查找库和头文件时只在 sysroot 内搜索，避免混用宿主机库
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# ARM Cortex-A7 编译优化标志（RV1126 使用 Cortex-A7 双核）
set(CMAKE_C_FLAGS_INIT   "-march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard -O2")
set(CMAKE_CXX_FLAGS_INIT "-march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard -O2")

# -----------------------------------------------------------------------
# 第三方库路径（交叉编译目标板库，根据实际路径修改）
# 若使用 Rockchip SDK，路径通常为：
#   /opt/rv1126-sdk/buildroot/output/host/arm-buildroot-linux-gnueabihf/sysroot/
# -----------------------------------------------------------------------
set(RV1126_SYSROOT_LIB  "${CMAKE_SYSROOT}/lib")
set(RV1126_SYSROOT_INC  "${CMAKE_SYSROOT}/include")

# OpenCV 路径（ARM 版本，由交叉编译 OpenCV 得到）
set(OpenCV_DIR "${CMAKE_SYSROOT}/share/OpenCV")

# ROCKX SDK 路径（Rockchip AI SDK，包含 librockx.so）
# 实际路径示例：/opt/rv1126-sdk/external/rockx/lib/
set(ROCKX_SDK_ROOT "${CMAKE_SYSROOT}/rockx")
set(ROCKX_LIB_DIR  "${ROCKX_SDK_ROOT}/lib")
set(ROCKX_INC_DIR  "${ROCKX_SDK_ROOT}/include")

# RK MPI（媒体处理接口，包含 VENC 编码器）
# 实际路径示例：/opt/rv1126-sdk/sysroot/usr/lib/
set(RKMPI_LIB_DIR "${CMAKE_SYSROOT}/lib")
set(RKMPI_INC_DIR "${CMAKE_SYSROOT}/include/rkmpi")

# FFmpeg 路径（ARM 版本）
set(FFMPEG_ROOT    "${CMAKE_SYSROOT}")
set(FFMPEG_LIB_DIR "${FFMPEG_ROOT}/lib")
set(FFMPEG_INC_DIR "${FFMPEG_ROOT}/include")

message(STATUS "===== RV1126 交叉编译工具链已加载 =====")
message(STATUS "C 编译器:   ${CMAKE_C_COMPILER}")
message(STATUS "C++ 编译器: ${CMAKE_CXX_COMPILER}")
message(STATUS "Sysroot:    ${CMAKE_SYSROOT}")
