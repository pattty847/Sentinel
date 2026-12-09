add_library(sentinel_profile STATIC
    ProfileTypes.hpp ProfileInternal.hpp
    ProfileSlab.hpp ProfileSlab.cpp
    Profile.hpp Profile.cpp ProfileStatistics.cpp
    ProfileLevels.hpp ProfileLevels.cpp
)
target_include_directories(sentinel_profile PUBLIC ${CMAKE_SOURCE_DIR}/libs/core)
set_target_properties(sentinel_profile PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
