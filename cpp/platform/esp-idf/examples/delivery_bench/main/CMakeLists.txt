# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# The bench is the tr_bench_arms component (cpp/bench/tr_bench_arms, named in the project's
# EXTRA_COMPONENT_DIRS); this is only the console wrapper that calls it.
idf_component_register(
    SRCS "app_main.cpp"
    INCLUDE_DIRS "."
    PRIV_REQUIRES tr_bench_arms freertos
    # The IRAM variant's placement, inert unless CONFIG_TR_BENCH_LIBTRACER_IRAM=y (Kconfig.projbuild).
    LDFRAGMENTS "libtracer_iram.lf"
)
