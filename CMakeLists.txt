cmake_minimum_required(VERSION 3.20)
project(LiveWallpaper LANGUAGES CXX)

find_package(FFMPEG REQUIRED)

add_executable(LiveWallpaper WIN32 engine/src/main.cpp)
target_compile_features(LiveWallpaper PRIVATE cxx_std_17)

target_include_directories(LiveWallpaper PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_directories(LiveWallpaper PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(LiveWallpaper PRIVATE
    user32
    shell32
    comdlg32
    d3d11
    dxgi
    ${FFMPEG_LIBRARIES}
)
