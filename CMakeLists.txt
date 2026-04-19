cmake_minimum_required(VERSION 3.20)

project(code_tantra_cpp_backend LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

FetchContent_Declare(
  asio
  GIT_REPOSITORY https://github.com/chriskohlhoff/asio.git
  GIT_TAG asio-1-30-2
)

FetchContent_MakeAvailable(asio)
set(ASIO_INCLUDE_DIR "${asio_SOURCE_DIR}/asio/include")

FetchContent_Declare(
  crow
  GIT_REPOSITORY https://github.com/CrowCpp/Crow.git
  GIT_TAG v1.2.1
)

FetchContent_Declare(
  nlohmann_json
  GIT_REPOSITORY https://github.com/nlohmann/json.git
  GIT_TAG v3.11.3
)

FetchContent_MakeAvailable(crow nlohmann_json)

add_executable(code_tantra_cpp_backend
  src/main.cpp
)

target_link_libraries(code_tantra_cpp_backend
  PRIVATE
    Crow::Crow
    nlohmann_json::nlohmann_json
    winhttp
    ws2_32
    mswsock
)

target_compile_definitions(code_tantra_cpp_backend
  PRIVATE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if(MSVC)
  target_compile_options(code_tantra_cpp_backend PRIVATE /W4 /permissive-)
else()
  target_compile_options(code_tantra_cpp_backend PRIVATE -Wall -Wextra -Wpedantic)
endif()
