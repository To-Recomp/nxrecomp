# Horizon run-time: guest memory, kernel (threads, handles, SVCs), IPC and HLE services.
find_package(Threads REQUIRED)

# Window system, audio device and controllers (SDL2): taken from the system or, with -DNXRT_FETCH_SDL=ON, downloaded and built.
option(NXRT_WITH_SDL "Build the SDL2 host back end (audio, controllers)" ON)
option(NXRT_FETCH_SDL "Download SDL2 when it is not installed" OFF)
set(NXRT_SDL_TARGET "")
if(NXRT_WITH_SDL)
  find_package(SDL2 CONFIG QUIET)
  if(NOT SDL2_FOUND AND NXRT_FETCH_SDL)
    include(FetchContent)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(SDL2 URL https://github.com/libsdl-org/SDL/releases/download/release-2.32.8/SDL2-2.32.8.tar.gz)
    FetchContent_MakeAvailable(SDL2)
  endif()
  if(TARGET SDL2::SDL2)
    set(NXRT_SDL_TARGET SDL2::SDL2)
  elseif(TARGET SDL2::SDL2-static)
    set(NXRT_SDL_TARGET SDL2::SDL2-static)
  elseif(TARGET SDL2-static)
    set(NXRT_SDL_TARGET SDL2-static)
  endif()
endif()
add_library(nxrt_runtime STATIC
  src/hostmem.cpp src/hostthread.cpp src/park.cpp src/memory.cpp src/npdm.cpp src/ipc.cpp
  src/kernel.cpp src/svc.cpp src/ipc_session.cpp src/hooks.cpp src/services.cpp
  src/runner.cpp src/services/sm.cpp src/services/system.cpp src/services/applet.cpp src/romfs.cpp src/services/fs.cpp src/services/ro.cpp
    src/services/bsd.cpp src/services/nifm.cpp src/services/ssl.cpp src/services/hid.cpp src/services/vi.cpp src/services/audio.cpp src/services/nvdrv.cpp src/host_null.cpp
    src/video/host1x.cpp src/video/nvdec.cpp src/video/vic.cpp src/video/vp9_header.cpp src/video/vpx.cpp)
target_include_directories(nxrt_runtime PUBLIC include)
target_include_directories(nxrt_runtime PRIVATE third_party/vpx)
if(NXRT_SDL_TARGET)
  target_sources(nxrt_runtime PRIVATE src/host_sdl.cpp)
  target_compile_definitions(nxrt_runtime PUBLIC NXRT_HAVE_SDL=1)
  target_link_libraries(nxrt_runtime PUBLIC ${NXRT_SDL_TARGET})
endif()
target_link_libraries(nxrt_runtime PUBLIC nxload Threads::Threads ${CMAKE_DL_LIBS})
if(MSVC)
  target_compile_options(nxrt_runtime PRIVATE /W3 /permissive-)
  target_compile_definitions(nxrt_runtime PUBLIC _CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
  target_compile_options(nxrt_runtime PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

add_subdirectory(nvn)
target_link_libraries(nxrt_runtime PUBLIC nxrt_nvn)

# nso-info (root CMakeLists) also prints main.npdm
target_sources(nso-info PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/npdm.cpp)
target_include_directories(nso-info PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)

# ---- tests ----
function(nxrt_test name)
  add_executable(${name} tests/${name}.cpp)
  target_link_libraries(${name} nxrt_runtime)
  add_test(NAME ${name} COMMAND ${name})
endfunction()
nxrt_test(ipc_test)
nxrt_test(memory_test)
nxrt_test(handle_test)
nxrt_test(host1x_test)
nxrt_test(vp9_header_test)
target_include_directories(vp9_header_test PRIVATE src/video)
nxrt_test(sync_test)
nxrt_test(ro_test)
nxrt_test(fake_guest_test)
nxrt_test(fs_test)
nxrt_test(services_test)
nxrt_test(host_test)

add_executable(nx-run ../tools/nx_run.cpp)
target_link_libraries(nx-run nxrt_runtime)
