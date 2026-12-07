cmake_minimum_required(VERSION 3.24)
project(omwocc CXX C)

set(OMWOCC_VERSION "0.1.3")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Same CRT as openmw.exe and the OSG DLLs (/MD, vc143).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")

# Root of OpenMW's prebuilt vcpkg deps for the exact openmw.exe we target
# (CI/deps_versions.msvc.sh at commit 73765c58: VCPKG_TAG=2026-02-24).
set(OPENMW_DEPS "" CACHE PATH "deps/vcpkg-x64-windows-2022-2026-02-24/installed/x64-windows")
if(NOT EXISTS "${OPENMW_DEPS}/include/osg/Version")
    message(FATAL_ERROR "OPENMW_DEPS does not contain include/osg/Version: ${OPENMW_DEPS}")
endif()

include(FetchContent)
FetchContent_Declare(minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG c3fcafdc10146beb5919319d0683e44e3c30d537) # v1.3.4
FetchContent_Declare(moc
    GIT_REPOSITORY https://github.com/GameTechDev/MaskedOcclusionCulling.git
    GIT_TAG 1fd7974456cffa481a1a534328a1d02523d19ce8)
FetchContent_GetProperties(minhook)
if(NOT minhook_POPULATED)
    FetchContent_Populate(minhook)
endif()
FetchContent_GetProperties(moc)
if(NOT moc_POPULATED)
    FetchContent_Populate(moc)
endif()

# MinHook (static)
file(GLOB MINHOOK_SRC "${minhook_SOURCE_DIR}/src/*.c" "${minhook_SOURCE_DIR}/src/hde/hde64.c")
add_library(minhook_static STATIC ${MINHOOK_SRC})
target_include_directories(minhook_static PUBLIC "${minhook_SOURCE_DIR}/include")

# Intel Masked Occlusion Culling (static). AVX-512 left out, as in MSOC.
add_library(moc_static STATIC
    "${moc_SOURCE_DIR}/MaskedOcclusionCulling.cpp"
    "${moc_SOURCE_DIR}/MaskedOcclusionCullingAVX2.cpp"
    "${moc_SOURCE_DIR}/MaskedOcclusionCullingAVX512.cpp")
set_source_files_properties("${moc_SOURCE_DIR}/MaskedOcclusionCullingAVX2.cpp"
    "${moc_SOURCE_DIR}/MaskedOcclusionCullingAVX512.cpp" PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
target_include_directories(moc_static PUBLIC "${moc_SOURCE_DIR}")

# The injected DLL
add_library(omwocc SHARED src/omwocc.cpp)
target_compile_definitions(omwocc PRIVATE OMWOCC_VERSION="${OMWOCC_VERSION}" NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(omwocc PRIVATE "${OPENMW_DEPS}/include")
target_link_libraries(omwocc PRIVATE minhook_static moc_static
    "${OPENMW_DEPS}/lib/osg.lib" "${OPENMW_DEPS}/lib/osgUtil.lib" "${OPENMW_DEPS}/lib/OpenThreads.lib")

# The launcher
add_executable(omwocc-launcher WIN32 launcher/launcher.cpp)
target_compile_definitions(omwocc-launcher PRIVATE UNICODE _UNICODE)
