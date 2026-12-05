// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "gdxsv.pb.h"

// Removes every patch whose disc and codes are not in the client's table (gdxsv_known_patches.inc);
// the others keep their order.
void gdxsv_drop_unknown_patches(google::protobuf::RepeatedPtrField<proto::GamePatch>* patches);
