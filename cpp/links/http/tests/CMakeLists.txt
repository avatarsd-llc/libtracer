# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The http module's own tests (#3254). Each links `libtracer_http` (and so the platform,
# links/common and core) and not the WebSocket link or the library around the modules;
# libtracer_link_module_tests, at the end, labels them `http` and builds them with
# `libtracer_http_tests`. The responder's full suite runs behind a WebSocket server's seam, in the
# ws module's tests (http_responder_test).

# The module alone: a request handed over the raw-HTTP seam is answered on the wait module. The
# installed-package consumer (cpp/tests/packaging) builds the same program against
# `libtracer::http`.
add_executable(http_alone_test http_alone_test.cpp)
target_link_libraries(http_alone_test PRIVATE libtracer_http)
libtracer_test_warnings(http_alone_test)
add_test(NAME http_alone COMMAND http_alone_test)

libtracer_link_module_tests(http)
