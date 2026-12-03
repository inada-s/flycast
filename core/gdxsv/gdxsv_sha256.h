// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <string>

// Lowercase hex SHA-256 (FIPS 180-4) of the bytes.
std::string gdxsv_sha256_hex(const void* data, size_t size);
