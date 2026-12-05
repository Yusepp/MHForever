# minicoro v0.2.0 (https://github.com/edubart/minicoro, 02dad0f), Unlicense or MIT-0 (LICENSE). Unmodified minicoro.h;
# its implementation is compiled in platforms/psp/runtime/src/fiber.cpp.
add_library(mhf_minicoro INTERFACE)
target_include_directories(mhf_minicoro SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
