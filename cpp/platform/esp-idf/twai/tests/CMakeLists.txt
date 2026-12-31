# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# The twai module's host suites (#3256): the chip TU (../src/twai_link.cpp) compiled here against
# host fakes of the IDF facilities its contract rests on (fake_twai.hpp, and the esp-idf
# platform's shared fakes in ../../tests/host/fake_idf). They carry the ctest label `twai`.
#
# The link delivers through the lwip-sockets block's wait adapter (#2261), which a host build of
# the library does not compile: its `wait` seam is epoll's, with another wait_source_t. So the
# suites link NO libtracer. twai_host_fixture is the link, the REAL wait_lwip.cpp and the core
# sources those two call, built with a chip's config fragment (config/), whose folder answers
# ahead of the test build's and of any preset a CI leg puts in CMAKE_CXX_FLAGS. The seams under
# them (sync, thread_id) are the library's, through its include directories.
set(_libtracer_esp_fakes "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/host/fake_idf")
add_library(twai_host_fixture STATIC fake_twai.cpp
    ${LIBTRACER_SOURCES_TWAI} ${LIBTRACER_SOURCES_WAIT_LWIP} ${LIBTRACER_SOURCES_CORE})
target_include_directories(twai_host_fixture PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/config" "${CMAKE_CURRENT_SOURCE_DIR}" "${_libtracer_esp_fakes}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../include"
    $<TARGET_PROPERTY:libtracer,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_definitions(twai_host_fixture PUBLIC
    $<TARGET_PROPERTY:libtracer,INTERFACE_COMPILE_DEFINITIONS>)
target_compile_features(twai_host_fixture PUBLIC cxx_std_23)
target_link_libraries(twai_host_fixture PUBLIC Threads::Threads)

# #962 — the TWAI link's TX BACKPRESSURE window: the chip TU compiled against a host fake of
# esp_driver_twai's node API plus the FreeRTOS semaphores it is built on (fake_twai.hpp).
# It is the first host target to compile that TU, so the TWAI link's own FULL policy was untested
# on any host before it. It is NOT the first host coverage of the CAN plane: transport_can_vcan_test drives real socketcan_link_t instances over kernel vcan0 and
# has its own CI leg (.github/workflows/can-vcan-e2e.yml). The gap this closes is the TWAI link,
# not CAN.
#
# The fake's semaphore counts callers parked in xSemaphoreTake AT ONCE, which is what makes "the
# wait was serialized behind the write lock" observable rather than a code reading. No socket is
# interposed and none is opened: the TWAI plane has none.
add_executable(twai_backpressure_test twai_backpressure_test.cpp)
target_link_libraries(twai_backpressure_test PRIVATE twai_host_fixture)
libtracer_test_warnings(twai_backpressure_test)
add_test(NAME twai_backpressure COMMAND twai_backpressure_test)
# Wall-clock separations of 3-5x, on a suite that also parks threads on purpose.
# Generous against a loaded runner, and still far under CTest's default.
set_tests_properties(twai_backpressure PROPERTIES TIMEOUT 60)

# #1029 — the same chip TU and the same fake, driven from the OTHER direction. The fake modelled
# TX only: twai_node_receive_from_isr failed unconditionally and the registered rx-done callback
# was never invoked, so twai_link_t::on_rx_done_isr ran only on silicon. With
# script_rx/deliver_one_rx (the mirror of complete_one_tx) this pins what that body decides: the
# seam's shared ingress rule (can_rx_admissible, #931 — the rule the two platform links diverged
# on once), the DLC decode capped at the classic width, and the handoff from the ISR DROPPING
# rather than blocking when the ring is full. #2261 adds the handoff's cost, counted: one doorbell
# per burst at 64 B to 16 KiB, none on a quiet bus, 16 B a queued frame, and no call into lwIP
# from a node whose only link is a bus.
add_executable(twai_rx_ingress_test twai_rx_ingress_test.cpp)
target_link_libraries(twai_rx_ingress_test PRIVATE twai_host_fixture)
libtracer_test_warnings(twai_rx_ingress_test)
add_test(NAME twai_rx_ingress COMMAND twai_rx_ingress_test)
# One case parks the driving thread on purpose; all are sub-second. Generous against a loaded
# runner.
set_tests_properties(twai_rx_ingress PROPERTIES TIMEOUT 60)

libtracer_link_module_tests(twai)
