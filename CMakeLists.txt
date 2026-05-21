cmake_minimum_required(VERSION 3.16)
project(poco_file_storage_api LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Poco REQUIRED COMPONENTS Foundation Util Net JSON)

add_executable(file_storage_api src/main.cpp)

target_link_libraries(file_storage_api
    PRIVATE
        Poco::Foundation
        Poco::Util
        Poco::Net
        Poco::JSON
)

target_compile_options(file_storage_api PRIVATE -Wall -Wextra -Wpedantic)
