cmake_minimum_required(VERSION 3.20)
project(MITS_Campus_Management_System VERSION 1.0.0 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)
# Crow v1.2.1 uses legacy standalone-Asio names (io_service/from_string).
# Pin Asio to a compatible release instead of picking a newer Homebrew header.
FetchContent_Declare(asio
  URL https://github.com/chriskohlhoff/asio/archive/refs/tags/asio-1-28-2.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_GetProperties(asio)
if(NOT asio_POPULATED)
  FetchContent_Populate(asio)
endif()
set(ASIO_INCLUDE_DIR "${asio_SOURCE_DIR}/asio/include" CACHE PATH "" FORCE)
include_directories(BEFORE "${ASIO_INCLUDE_DIR}")
add_compile_definitions(ASIO_STANDALONE)
set(CROW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CROW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(Crow
  GIT_REPOSITORY https://github.com/CrowCpp/Crow.git
  GIT_TAG v1.2.1
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(Crow)

find_package(SQLite3 REQUIRED)
find_package(OpenSSL REQUIRED)
add_executable(mits_server src/main.cpp)
target_link_libraries(mits_server PRIVATE Crow::Crow SQLite3::SQLite3 OpenSSL::Crypto)
target_compile_definitions(mits_server PRIVATE MITS_WEB_DIR="${CMAKE_SOURCE_DIR}/web")
if(APPLE)
  target_link_libraries(mits_server PRIVATE "-framework Security")
endif()
