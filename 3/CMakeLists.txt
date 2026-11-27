cmake_minimum_required(VERSION 3.16)

project(CounterLab LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(counter main.cpp shared_counter.cpp log.cpp child_process.cpp shutdown.cpp storage.cpp)

find_package(Threads REQUIRED)
target_link_libraries(counter PRIVATE Threads::Threads)
