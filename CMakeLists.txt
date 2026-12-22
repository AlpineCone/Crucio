cmake_minimum_required(VERSION 3.25)
project(crucio VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(CRUCIO_SANITIZE "Build with the address and undefined-behavior sanitizers" OFF)

add_library(crucioCompiler STATIC
  source/syntax/Dump.cpp
  source/syntax/Lexer.cpp
  source/syntax/Parser.cpp
  source/syntax/Token.cpp
  source/text/Diagnostics.cpp
  source/text/SourceFile.cpp)
target_include_directories(crucioCompiler PUBLIC source)
if(MSVC)
  target_compile_options(crucioCompiler PUBLIC /W4 /WX /utf-8 /permissive-)
else()
  target_compile_options(crucioCompiler PUBLIC -Wall -Wextra -Wpedantic -Werror)
endif()
if(CRUCIO_SANITIZE)
  target_compile_options(crucioCompiler PUBLIC -fsanitize=address,undefined -fno-sanitize-recover=all -g)
  target_link_options(crucioCompiler PUBLIC -fsanitize=address,undefined)
endif()

# The parser limits how deep code may nest, and that limit assumes this stack.
if(WIN32)
  add_link_options(/STACK:8388608)
endif()

add_executable(crucio source/driver/Main.cpp)
target_link_libraries(crucio PRIVATE crucioCompiler)

enable_testing()
add_executable(parserTests tests/compiler/ParserTests.cpp)
target_link_libraries(parserTests PRIVATE crucioCompiler)
target_compile_definitions(parserTests PRIVATE CRUCIO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME parser COMMAND parserTests)
