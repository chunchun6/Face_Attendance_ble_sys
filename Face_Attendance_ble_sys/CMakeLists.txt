# =============================================================================
# 顶层 CMakeLists.txt
# 项目：RV1126 人脸考勤打卡与视频推流系统
# 编译器要求：C++14 及以上，ARM 交叉编译
# =============================================================================

cmake_minimum_required(VERSION 3.10)
project(face_attendance VERSION 1.0.0 LANGUAGES C CXX)

# C++14 标准（required for std::make_unique 等特性）
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 构建类型默认 Release
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")

# =============================================================================
# 头文件搜索路径
# =============================================================================
include_directories(
    ${CMAKE_SOURCE_DIR}/include      # 工程自身头文件
    ${CMAKE_SOURCE_DIR}/mock         # 硬件模拟接口头文件
    # -- 以下路径在真实 RV1126 环境中由工具链文件提供 --
    # ${ROCKX_INC_DIR}               # ROCKX SDK 头文件
    # ${RKMPI_INC_DIR}               # RK MPI 头文件（VENC）
    # ${FFMPEG_INC_DIR}              # FFmpeg 头文件
)

# =============================================================================
# 查找第三方库
# =============================================================================

# --- OpenCV ---
# 交叉编译时需指定 OpenCV_DIR 到 ARM 版本的 cmake 配置目录
# 宿主机调试时可使用系统 OpenCV
find_package(OpenCV REQUIRED COMPONENTS core highgui imgproc videoio)
if(OpenCV_FOUND)
    message(STATUS "OpenCV 版本: ${OpenCV_VERSION}")
    include_directories(${OpenCV_INCLUDE_DIRS})
else()
    message(FATAL_ERROR "未找到 OpenCV，请检查 OpenCV_DIR 配置")
endif()

# --- SQLite3 ---
find_package(PkgConfig REQUIRED)
pkg_check_modules(SQLITE3 REQUIRED sqlite3)
include_directories(${SQLITE3_INCLUDE_DIRS})

# --- FFmpeg ---
# 在 ARM 环境中 FFmpeg 库需交叉编译版本
# pkg_check_modules(FFMPEG REQUIRED libavformat libavcodec libavutil libswscale)
# 若 pkg-config 不可用，手动指定：
set(FFMPEG_LIBS avformat avcodec avutil swscale swresample)

# --- pthread ---
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# --- BlueZ 蓝牙库（libbluetooth）---
# 在目标板环境中需安装 bluez-dev 包
# pkg_check_modules(BLUETOOTH REQUIRED bluetooth)
# 手动指定（交叉编译时）：
set(BT_LIBS bluetooth)

# =============================================================================
# 工程源文件列表
# =============================================================================
set(SOURCES
    src/main.cpp
    src/capture_thread.cpp
    src/inference_thread.cpp
    src/attendance_thread.cpp
    src/face_db.cpp
    src/ble_push.cpp
    src/venc_rtmp.cpp
)

# =============================================================================
# 可执行文件
# =============================================================================
add_executable(face_attendance ${SOURCES})

# =============================================================================
# 链接库
# =============================================================================
target_link_libraries(face_attendance
    # OpenCV
    ${OpenCV_LIBS}

    # SQLite3
    ${SQLITE3_LIBRARIES}

    # FFmpeg（根据实际安装的模块调整）
    # 在交叉编译环境中需指定 -L${FFMPEG_LIB_DIR}
    ${FFMPEG_LIBS}

    # 线程库
    Threads::Threads

    # 蓝牙库
    ${BT_LIBS}

    # ROCKX AI 推理库（真实环境取消注释）
    # -L${ROCKX_LIB_DIR} rockx

    # RK MPI 媒体处理库（真实环境取消注释）
    # -L${RKMPI_LIB_DIR} rkmpi

    # 动态链接标准库
    dl
    m
)

# =============================================================================
# 编译选项
# =============================================================================
target_compile_options(face_attendance PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    # 在 RV1126 上启用 NEON 向量化加速（工具链文件中已全局设置）
    # -mfpu=neon-vfpv4
)

# 定义宏：使用模拟硬件接口（去掉此宏则使用真实 SDK）
target_compile_definitions(face_attendance PRIVATE
    USE_MOCK_ROCKX=1    # 使用 ROCKX 模拟接口
    USE_MOCK_VENC=1     # 使用 VENC 模拟接口
    USE_MOCK_BLE=1      # 使用 BLE 模拟接口（没有蓝牙硬件时）
)

# =============================================================================
# 安装规则（部署到目标板）
# =============================================================================
install(TARGETS face_attendance
    RUNTIME DESTINATION /opt/face_attendance/bin
)

# 安装模型文件（真实环境中包含 ROCKX 模型）
# install(DIRECTORY ${CMAKE_SOURCE_DIR}/models/
#     DESTINATION /opt/face_attendance/models
# )

message(STATUS "===== 配置完成，目标：face_attendance =====")
message(STATUS "使用模拟硬件接口（USE_MOCK_ROCKX/VENC/BLE = 1）")
message(STATUS "在真实 RV1126 上编译时，请去掉上述宏定义并链接真实 SDK")
