# Keep TBB_STRICT at its default outside MSVC. Disabling it makes oneTBB
# rewrite macOS -Werror=<availability> flags into bare =<availability> tokens.
set(_tbb_strict "")
if (MSVC)
    # ARM64EC: /FIintrin.h makes cl warn C4163 for x86-only intrinsics
    # (__rdtsc, _mm_mfence) that softintrin handles at link time; TBB's default
    # warnings-as-errors turns those fatal.
    set(_tbb_strict -DTBB_STRICT=OFF)
endif ()

bambustudio_add_cmake_project(
    TBB
    URL "https://github.com/oneapi-src/oneTBB/archive/refs/tags/v2021.5.0.zip"
    URL_HASH SHA256=83ea786c964a384dd72534f9854b419716f412f9d43c0be88d41874763e7bb47
    PATCH_COMMAND ${CMAKE_COMMAND} -DMSVC:BOOL=${MSVC} -P ${CMAKE_CURRENT_LIST_DIR}/patch_tbb.cmake
    CMAKE_ARGS
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5
        ${_tbb_strict}
        -DTBB_BUILD_SHARED=OFF
        -DTBB_BUILD_TESTS=OFF
        -DTBB_TEST=OFF
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON
        -DCMAKE_DEBUG_POSTFIX=_debug
)

if (MSVC)
    add_debug_dep(dep_TBB)
endif ()


