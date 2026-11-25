cmake_minimum_required(VERSION 3.20.0)

# xiao_nrf54lm20a is not in NCS v3.4.1; it is vendored from v3.5.0-preview3
# under boards/. Pass -DBOARD_ROOT=<this dir> so sysbuild can see it too.
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(servo_confirm)

target_sources(app PRIVATE
	src/main.c
	src/servo.c
	src/servo_svc.c
	src/lock.c
)
