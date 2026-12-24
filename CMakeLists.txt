cmake_minimum_required(VERSION 3.25)
project(crucio VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

# The program needs no other files, and this is how LLVM is built.
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)

option(CRUCIO_SANITIZE "Build with the address and undefined-behavior sanitizers" OFF)

add_library(crucioCompiler STATIC
  source/syntax/Comments.cpp
  source/syntax/Declarations.cpp
  source/syntax/Dump.cpp
  source/syntax/Lexer.cpp
  source/syntax/Parser.cpp
  source/syntax/Token.cpp
  source/syntax/Format.cpp
  source/syntax/Walk.cpp
  source/text/CommentText.cpp
  source/text/Diagnostics.cpp
  source/text/Markdown.cpp
  source/text/SourceFile.cpp)
target_include_directories(crucioCompiler PUBLIC source)
if(MSVC)
  target_compile_options(crucioCompiler PUBLIC /W4 /WX /utf-8 /permissive-)
else()
  target_compile_options(crucioCompiler PUBLIC -Wall -Wextra -Wpedantic -Werror)
endif()
if(CRUCIO_SANITIZE)
  # LLVM has no information about types, which `vptr` needs.
  target_compile_options(crucioCompiler PUBLIC -fsanitize=address,undefined -fno-sanitize=vptr -fno-sanitize-recover=all -g)
  target_link_options(crucioCompiler PUBLIC -fsanitize=address,undefined)
endif()

# The parser limits how deep code may nest, and that limit assumes this stack.
if(WIN32)
  add_link_options(/STACK:8388608)
endif()

add_executable(crucio source/driver/Files.cpp source/driver/Format.cpp source/driver/Main.cpp)
target_link_libraries(crucio PRIVATE crucioCompiler)

# Without LLVM the result can only check syntax. Set CMAKE_PREFIX_PATH to an
# unpacked package from github.com/AlpineJoyrider/CompilerBackend to get the
# whole compiler.
find_package(LLVMClangStatic CONFIG)
if(LLVMClangStatic_FOUND)
  include(cmake/EmbedArchives.cmake)
  set(clangHeaders "${CMAKE_CURRENT_BINARY_DIR}/ClangHeaders.cpp")
  embed_clang_headers("${LLVMClangStatic_RESOURCE_DIR}/include" "${clangHeaders}")
  set(linuxLibrary "${CMAKE_CURRENT_BINARY_DIR}/Linux.cpp")
  embed_archive("${CMAKE_CURRENT_SOURCE_DIR}/runtime/linux.tar.zst" packedLinux 8000000 "${linuxLibrary}")
  set(windowsLibrary "${CMAKE_CURRENT_BINARY_DIR}/Windows.cpp")
  embed_archive("${CMAKE_CURRENT_SOURCE_DIR}/runtime/windows.tar.zst" packedWindows 100000000 "${windowsLibrary}")
  set(glibcLibrary "${CMAKE_CURRENT_BINARY_DIR}/Glibc.cpp")
  embed_archive("${CMAKE_CURRENT_SOURCE_DIR}/runtime/glibc.tar.zst" packedGlibc 20000000 "${glibcLibrary}")
  set(androidLibrary "${CMAKE_CURRENT_BINARY_DIR}/Android.cpp")
  embed_archive("${CMAKE_CURRENT_SOURCE_DIR}/runtime/android.tar.zst" packedAndroid 20000000 "${androidLibrary}")
  set(macosLibrary "${CMAKE_CURRENT_BINARY_DIR}/Macos.cpp")
  embed_archive("${CMAKE_CURRENT_SOURCE_DIR}/runtime/macos.tar.zst" packedMacos 1000000 "${macosLibrary}")
  include(cmake/EmbedLibrary.cmake)
  embed_library("${CMAKE_CURRENT_BINARY_DIR}/Library.cpp")
  # The headers of Clang do not compile as C++23 with MSVC.
  add_library(crucioClang OBJECT
    source/backend/Linker.cpp
    source/c/Archives.cpp
    source/c/Clang.cpp
    source/c/Compile.cpp
    source/c/ObjectFiles.cpp
    source/c/Headers.cpp
    source/c/SystemLibrary.cpp)
  set_target_properties(crucioClang PROPERTIES CXX_STANDARD 20)
  add_library(crucioBackend STATIC
    $<TARGET_OBJECTS:crucioClang>
    ${clangHeaders}
    ${linuxLibrary}
    ${windowsLibrary}
    ${glibcLibrary}
    ${androidLibrary}
    ${macosLibrary}
    "${CMAKE_CURRENT_BINARY_DIR}/Library.cpp"
    source/backend/CodeGenerator.cpp
    source/c/Calls.cpp
    source/c/ExportHeader.cpp
    source/comptime/Interpreter.cpp
    source/debugger/Adapter.cpp
    source/debugger/Control.cpp
    source/debugger/Values.cpp
    source/driver/Analysis.cpp
    source/driver/Build.cpp
    source/driver/Documentation.cpp
    source/driver/Packages.cpp
    source/driver/Project.cpp
    source/semantic/Checker.cpp
    source/semantic/Index.cpp
    source/semantic/Module.cpp
    source/semantic/Moves.cpp
    source/semantic/NameStyle.cpp
    source/semantic/Registers.cpp
    source/semantic/Scopes.cpp
    source/semantic/Types.cpp
    source/server/Answers.cpp
    source/server/Explanations.cpp
    source/server/LanguageServer.cpp
    source/server/Keywords.cpp
    source/server/Messages.cpp
    source/server/Suggestions.cpp
    source/server/Workspace.cpp)
  foreach(library IN ITEMS crucioClang crucioBackend)
    target_link_libraries(${library} PUBLIC crucioCompiler LLVMClangStatic::LLVMClangStatic)
    # As LLVM itself is built.
    if(MSVC)
      target_compile_options(${library} PRIVATE /GR- /Zc:preprocessor /external:W0 /wd4244 /wd4702) # Those two are about LLVM.
      target_compile_definitions(${library} PRIVATE _CRT_SECURE_NO_WARNINGS CLANG_BUILD_STATIC)
    else()
      target_compile_options(${library} PRIVATE -fno-rtti)
      # GCC takes the number in a small APInt for the address of a large one.
      target_compile_options(${library} PRIVATE $<$<CXX_COMPILER_ID:GNU>:-Wno-free-nonheap-object>)
    endif()
  endforeach()
  target_link_libraries(crucio PRIVATE crucioBackend)
  target_compile_definitions(crucio PRIVATE CRUCIO_HAS_BACKEND)
else()
  message(WARNING "LLVMClangStatic was not found, so 'crucio build' is left out")
endif()

enable_testing()
add_executable(parserTests tests/compiler/ParserTests.cpp)
target_link_libraries(parserTests PRIVATE crucioCompiler)
target_compile_definitions(parserTests PRIVATE CRUCIO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME parser COMMAND parserTests)
# MSVC has no 128-bit integers to compare with.
if(NOT MSVC)
  add_executable(runtimeTests tests/compiler/RuntimeTests.c)
  target_link_libraries(runtimeTests PRIVATE m)
  add_test(NAME runtime COMMAND runtimeTests)
endif()
