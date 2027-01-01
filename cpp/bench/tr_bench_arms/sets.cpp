/**
 * @file
 * @brief @ref tr::bench::shared_arm_sets: the arm sets every target runs, in order (#3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#include "table.hpp"

void tr::bench::shared_arm_sets(table_t& out) {
    delivery_arms(out);
    spelling_arms(out);
    field_write_arms(out);
    plain_value_arms(out);
    control_arms(out);
}
