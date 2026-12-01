#
# Copyright (c) 2021 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
#

cmake_minimum_required(VERSION 3.20.0)

# Memfault project key, kept out of git: lock_matter/memfault_key.conf holds one line,
# CONFIG_MEMFAULT_NCS_PROJECT_KEY="<key>" (README.md, "Memfault project key").
set(MEMFAULT_KEY_CONF ${CMAKE_CURRENT_LIST_DIR}/memfault_key.conf)
if(NOT EXISTS ${MEMFAULT_KEY_CONF})
  message(FATAL_ERROR "Missing ${MEMFAULT_KEY_CONF}: create it with "
    "CONFIG_MEMFAULT_NCS_PROJECT_KEY=\"<key>\" (Memfault project settings)")
endif()
list(APPEND EXTRA_CONF_FILE ${MEMFAULT_KEY_CONF})

# Key shared with the buzzer, kept out of git: lock_matter/door_link_key.conf holds one line,
# CONFIG_DOOR_LINK_KEY="<64 hex digits>" (README.md, "Buzz + door"). Without the file, the
# build leaves the door link out.
set(DOOR_LINK_KEY_CONF ${CMAKE_CURRENT_LIST_DIR}/door_link_key.conf)
if(EXISTS ${DOOR_LINK_KEY_CONF})
  list(APPEND EXTRA_CONF_FILE ${DOOR_LINK_KEY_CONF})
else()
  message(WARNING "No ${DOOR_LINK_KEY_CONF}: building without the door link")
  list(APPEND EXTRA_CONF_FILE ${CMAKE_CURRENT_LIST_DIR}/door_link_off.conf)
endif()

# BLE fallback pairing passkey, kept out of git: lock_matter/ble_passkey.conf holds one line,
# CONFIG_LOCK_BLE_PASSKEY=<0-999999> (README.md, "BLE fallback").
set(BLE_PASSKEY_CONF ${CMAKE_CURRENT_LIST_DIR}/ble_passkey.conf)
if(NOT EXISTS ${BLE_PASSKEY_CONF})
  message(FATAL_ERROR "Missing ${BLE_PASSKEY_CONF}: create it with "
    "CONFIG_LOCK_BLE_PASSKEY=<0-999999>")
endif()
list(APPEND EXTRA_CONF_FILE ${BLE_PASSKEY_CONF})

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(matter-lock)

# NORDIC SDK APP START

# Include Data Model and ZAP utils
include(${ZEPHYR_NCS_MATTER_MODULE_DIR}/cmake/sample.cmake)

ncs_get_zap_parent_dir(ZAP_PARENT_DIR)
zephyr_include_directories(${ZAP_PARENT_DIR})

# Images signed with MCUboot's public demo key can be installed by anyone (SMP is open), so
# refuse to build with it. Pass the lock's own key, see README.md ("Signing key").
if(CONFIG_MCUBOOT_SIGNATURE_KEY_FILE MATCHES "root-(ed25519|ec-p256|rsa-2048)\\.pem$")
  message(FATAL_ERROR "Signing with MCUboot's demo key ${CONFIG_MCUBOOT_SIGNATURE_KEY_FILE}: "
    "add -DSB_CONFIG_BOOT_SIGNATURE_KEY_FILE=\\\"<repo>/lock_matter/keys/mcuboot-ed25519.pem\\\"")
endif()

# Memfault user config: the lock's heartbeat metrics.
zephyr_include_directories(memfault_config)

# Servo, relay and reed driver shared with the bench firmware.
set(LOCK_HW_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../servo_confirm/src)

target_include_directories(app PRIVATE
  src
  ${LOCK_HW_DIR}
)

target_sources(app PRIVATE
  src/app_task.cpp
  src/battery.cpp
  src/bolt_lock_manager.cpp
  src/main.cpp
  src/nor_dpd.c
  src/zcl_callbacks.cpp
  ${LOCK_HW_DIR}/lock.c
  ${LOCK_HW_DIR}/servo.c
)

target_sources_ifdef(CONFIG_LOCK_DOOR_LINK app PRIVATE src/door_link.cpp)
target_sources_ifdef(CONFIG_LOCK_POWER_STEPS app PRIVATE src/power_steps.cpp)
target_sources_ifdef(CONFIG_DOOR_LOCK_NUS_SERVICE app PRIVATE src/ble_fallback.cpp)
target_sources_ifdef(CONFIG_MCUMGR_GRP_OS_RESET_HOOK app PRIVATE src/smp_reset_guard.cpp)

# Do not treat warnings as errors while the variable may be uninitialized for this sample data model.
# In the door-lock-server implementation, there is a warning that the C++ "optional"
# variable may be uninitialized, but actually, it is wrongly interpreted by the Zephyr toolchain.
target_compile_options(matter-data-model PRIVATE -Wno-error=maybe-uninitialized)

ncs_configure_data_model()

# NORDIC SDK APP END
