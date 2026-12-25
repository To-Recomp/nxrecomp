# NVN: the Switch's graphics API implemented on OpenGL 4.5 (see docs/NVN.md). GL is loaded at run time (EGL/WGL), nothing to link.
add_library(nxrt_nvn STATIC
  shader/translate.cpp gl_context.cpp formats.cpp gpu.cpp nvn_state.cpp names.cpp png.cpp api_state.cpp api_objects.cpp api_cmd.cpp window_presenter.cpp)
target_include_directories(nxrt_nvn PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
target_link_libraries(nxrt_nvn PUBLIC nxrt_runtime Threads::Threads ${CMAKE_DL_LIBS})
if(WIN32)
  target_link_libraries(nxrt_nvn PUBLIC opengl32 gdi32 user32)   # WGL context creation (gl_context.cpp); GL entry points are loaded at run time
endif()
if(MSVC)
  target_compile_options(nxrt_nvn PRIVATE /W3 /permissive-)
else()
  target_compile_options(nxrt_nvn PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

# ---- tests (GPU tests print SKIP and exit 77 without an OpenGL 4.5 context) ----
function(nvn_test name)
  add_executable(${name} ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/${name}.cpp)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../tests)
  target_link_libraries(${name} nxrt_nvn nxrt_runtime)
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1" TIMEOUT 300)
endfunction()
nvn_test(nvn_gl_test)
nvn_test(nvn_shader_test)
nvn_test(nvn_table_test)
nvn_test(nvn_stress_test)
nvn_test(nvn_profile_test)
nvn_test(nvn_cache_test)

# nx-shader: runs the Maxwell translator on dumped shaders (NXRT_NVN_SHADER_DUMP), optionally through glslangValidator
add_executable(nx-shader ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/nx_shader.cpp shader/translate.cpp)
target_include_directories(nx-shader PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
# nx-shader-run: runs a dumped vertex/fragment pair offscreen with the buffers and textures of a traced draw (needs an OpenGL 4.5 context)
add_executable(nx-shader-run ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/nx_shader_run.cpp)
target_link_libraries(nx-shader-run nxrt_nvn nxrt_runtime)
