project(do_lib LANGUAGES CXX)

# Flash hooks, built into DarkTanos.so (client/): the bot client preloads that library into the
# browser, where its dlopen interposer installs the hooks once flash loads (do_lib_linux.cpp).
include_directories(../third_party/)

add_library(${PROJECT_NAME} OBJECT
    do_lib_linux.cpp
    disassembler.cpp
    ipc.cpp
    ipc_handler.cpp
    darkorbit.cpp
    leak_cleaner.cpp
    frame_limiter.cpp
    game_layout.cpp
    memory.cpp
    avm.cpp
    singleton.cpp
    flash_stuff.cpp
)
target_compile_options(${PROJECT_NAME} PRIVATE -Wall)

target_link_libraries(${PROJECT_NAME} PUBLIC subhook pthread ${CMAKE_DL_LIBS})
