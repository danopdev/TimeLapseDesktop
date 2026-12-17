cmake_minimum_required(VERSION 3.16)
project(TimeLapseDesktop VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTKMM REQUIRED IMPORTED_TARGET gtkmm-3.0)
find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs video videoio)

add_executable(timelapse src/main.cpp src/processor.cpp)
target_include_directories(timelapse PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(timelapse PRIVATE ${OpenCV_LIBS} PkgConfig::GTKMM)
target_compile_options(timelapse PRIVATE -Wall -Wextra -Wpedantic)

include(CTest)
if(BUILD_TESTING)
    add_executable(processor_test tests/processor_test.cpp src/processor.cpp)
    target_include_directories(processor_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(processor_test PRIVATE ${OpenCV_LIBS})
    target_compile_options(processor_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME processor_trim COMMAND processor_test)
    add_test(NAME cli_help COMMAND timelapse --help)
endif()

install(TARGETS timelapse RUNTIME DESTINATION bin)
