// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gdxsv_known_patches.h"

#include "types.h"

namespace {
struct GdxsvKnownPatchCode {
	int size;
	u32 address;
	u32 original;
	u32 changed;
};

struct GdxsvKnownPatch {
	const char* disk;
	const char* name;
	bool write_once;
	const GdxsvKnownPatchCode* codes;
	int code_count;
};

#include "gdxsv_known_patches.inc"

bool Matches(const GdxsvKnownPatch& known, const proto::GamePatch& patch) {
	if (patch.game_disk() != known.disk || patch.name() != known.name || patch.write_once() != known.write_once ||
		patch.codes_size() != known.code_count) {
		return false;
	}
	for (int i = 0; i < known.code_count; ++i) {
		const auto& code = patch.codes(i);
		const auto& k = known.codes[i];
		if (code.size() != k.size || code.address() != k.address || code.original() != k.original || code.changed() != k.changed) {
			return false;
		}
	}
	return true;
}

bool Known(const proto::GamePatch& patch) {
	for (const auto& known : kKnownPatches) {
		if (Matches(known, patch)) return true;
	}
	return false;
}
}  // namespace

void gdxsv_drop_unknown_patches(google::protobuf::RepeatedPtrField<proto::GamePatch>* patches) {
	int kept = 0;
	for (int i = 0; i < patches->size(); ++i) {
		const auto& patch = patches->Get(i);
		if (!Known(patch)) {
			WARN_LOG(COMMON, "game patch %s (%s, %d codes) is not in this client's table, not applied", patch.name().c_str(),
					 patch.game_disk().c_str(), patch.codes_size());
			continue;
		}
		if (i != kept) patches->SwapElements(i, kept);
		++kept;
	}
	patches->DeleteSubrange(kept, patches->size() - kept);
}
