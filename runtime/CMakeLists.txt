# Horizon run-time: guest memory, kernel (threads, handles, SVCs), IPC and HLE services.
find_package(Threads REQUIRED)
add_library(nxrt_runtime STATIC
  src/hostmem.cpp src/hostthread.cpp src/memory.cpp src/npdm.cpp src/ipc.cpp
  src/kernel.cpp src/svc.cpp src/ipc_session.cpp src/hooks.cpp src/services.cpp
  src/runner.cpp src/services/sm.cpp src/services/system.cpp src/services/applet.cpp src/romfs.cpp src/services/fs.cpp src/services/hid.cpp src/services/vi.cpp src/services/audio.cpp src/services/nvdrv.cpp src/host_null.cpp)
target_include_directories(nxrt_runtime PUBLIC include)
target_link_libraries(nxrt_runtime PUBLIC nxload Threads::Threads ${CMAKE_DL_LIBS})
if(MSVC)
  target_compile_options(nxrt_runtime PRIVATE /W3 /permissive-)
  target_compile_definitions(nxrt_runtime PUBLIC _CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
  target_compile_options(nxrt_runtime PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

# ---- tests ----
function(nxrt_test name)
  add_executable(${name} tests/${name}.cpp)
  target_link_libraries(${name} nxrt_runtime)
  add_test(NAME ${name} COMMAND ${name})
endfunction()
nxrt_test(ipc_test)
nxrt_test(memory_test)
nxrt_test(handle_test)
nxrt_test(sync_test)
nxrt_test(fake_guest_test)
nxrt_test(fs_test)
nxrt_test(services_test)

add_executable(nx-run ../tools/nx_run.cpp)
target_link_libraries(nx-run nxrt_runtime)
