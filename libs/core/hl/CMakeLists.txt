# Offline only. Neither target is linked into the serving binaries.
add_library(sentinel_hl STATIC Pipe.cpp L4Reducer.cpp)
target_include_directories(sentinel_hl PUBLIC ..)

add_library(sentinel_hl_roll STATIC Roll.cpp)
target_link_libraries(sentinel_hl_roll PUBLIC sentinel_hl sentinel_core Qt6::Core)
