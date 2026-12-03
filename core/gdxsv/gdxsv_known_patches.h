// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "gdxsv.pb.h"

// Removes every patch that is not in the client's table (gdxsv_known_patches.inc): same disc, name,
// write_once and codes. Returns how many were removed.
int gdxsv_drop_unknown_patches(google::protobuf::RepeatedPtrField<proto::GamePatch>* patches);
