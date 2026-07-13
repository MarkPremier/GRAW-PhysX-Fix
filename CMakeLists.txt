cmake_minimum_required(VERSION 3.10)
project(PhysXShim LANGUAGES CXX)

# Must build as 32-bit -- GRAW is a 32-bit application
# Use: cmake -A Win32 ..
# Or with MinGW: cmake -G "MinGW Makefiles" -DCMAKE_C_FLAGS=-m32 -DCMAKE_CXX_FLAGS=-m32 ..

add_library(PhysXLoader SHARED
    PhysXLoader.cpp
    PhysXLoader.def
)

target_compile_definitions(PhysXLoader PRIVATE
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
)

# Link against advapi32 for registry access
target_link_libraries(PhysXLoader PRIVATE advapi32)

# Static link the CRT so there are no runtime dependencies
if(MSVC)
    set_property(TARGET PhysXLoader PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
    # Ensure 32-bit
    target_compile_options(PhysXLoader PRIVATE /W3)
else()
    # MinGW / GCC
    target_compile_options(PhysXLoader PRIVATE -m32 -Wall)
    target_link_options(PhysXLoader PRIVATE -m32 -static)
endif()

set_target_properties(PhysXLoader PROPERTIES
    OUTPUT_NAME "PhysXLoader"
    PREFIX ""
    SUFFIX ".dll"
)
