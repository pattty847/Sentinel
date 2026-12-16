add_executable(sentinel_lab main.cpp)
target_link_libraries(sentinel_lab PRIVATE sentinel_lab_lib)
set_target_properties(sentinel_lab PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/apps/sentinel-lab$<$<BOOL:${CMAKE_CONFIGURATION_TYPES}>:/$<CONFIG>>"
    OUTPUT_NAME "sentinel-lab")
qt_add_resources(sentinel_lab lab_qml PREFIX "/lab" FILES Main.qml)

# The drawing experiment runs without a stream client, recorded data or a GPU.
set(sketch_dir "${PROJECT_SOURCE_DIR}/libs/gui/lab/sketch")
add_library(sketch_lab_lib STATIC
    ${PROJECT_SOURCE_DIR}/libs/gui/drawing/Geometry.cpp
    ${sketch_dir}/Recording.cpp
    ${sketch_dir}/Canvas.cpp
    ${sketch_dir}/Board.cpp
    ${sketch_dir}/Marks.cpp
    ${sketch_dir}/Market.cpp
    ${sketch_dir}/Scene.cpp
    ${sketch_dir}/Interaction.cpp
    ${sketch_dir}/Archive.cpp
    ${sketch_dir}/Tools.cpp
    ${PROJECT_SOURCE_DIR}/libs/gui/render/ChartRaster.cpp
    ${sketch_dir}/Refinement.cpp
    ${sketch_dir}/Picker.cpp
    ${sketch_dir}/Plot.cpp
    ${sketch_dir}/Lab.cpp
    ${sketch_dir}/Library.cpp)
target_include_directories(sketch_lab_lib PUBLIC "${PROJECT_SOURCE_DIR}/libs/gui" PRIVATE "${PROJECT_SOURCE_DIR}/libs/core")
target_link_libraries(sketch_lab_lib PUBLIC Qt6::Widgets)
add_executable(sentinel_sketch_lab MACOSX_BUNDLE sketch-main.cpp)
target_link_libraries(sentinel_sketch_lab PRIVATE sketch_lab_lib)
set_target_properties(sentinel_sketch_lab PROPERTIES
    OUTPUT_NAME "Sketch Lab"
    MACOSX_BUNDLE_GUI_IDENTIFIER "org.sentinel.sketchlab")
