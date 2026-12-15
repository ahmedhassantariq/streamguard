# Minimal FFmpeg finder. Creates FFmpeg::<component> imported targets.
# Hints: FFMPEG_ROOT (e.g. the obs-deps folder, which contains include/ and lib/).
#
#   find_package(FFmpeg REQUIRED COMPONENTS avformat avcodec avutil)

include(FindPackageHandleStandardArgs)

set(_ffmpeg_hints "${FFMPEG_ROOT}" "$ENV{FFMPEG_ROOT}")

foreach(_c IN LISTS FFmpeg_FIND_COMPONENTS)
  find_path(FFmpeg_${_c}_INCLUDE_DIR NAMES "lib${_c}/${_c}.h" "lib${_c}/version.h"
    HINTS ${_ffmpeg_hints} PATH_SUFFIXES include)
  find_library(FFmpeg_${_c}_LIBRARY NAMES ${_c} "lib${_c}"
    HINTS ${_ffmpeg_hints} PATH_SUFFIXES lib lib64 bin)

  if(FFmpeg_${_c}_INCLUDE_DIR AND FFmpeg_${_c}_LIBRARY)
    set(FFmpeg_${_c}_FOUND TRUE)
    if(NOT TARGET FFmpeg::${_c})
      add_library(FFmpeg::${_c} UNKNOWN IMPORTED)
      set_target_properties(FFmpeg::${_c} PROPERTIES
        IMPORTED_LOCATION "${FFmpeg_${_c}_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${FFmpeg_${_c}_INCLUDE_DIR}")
    endif()
  endif()
  mark_as_advanced(FFmpeg_${_c}_INCLUDE_DIR FFmpeg_${_c}_LIBRARY)
endforeach()

find_package_handle_standard_args(FFmpeg HANDLE_COMPONENTS
  REQUIRED_VARS FFmpeg_avutil_INCLUDE_DIR)
