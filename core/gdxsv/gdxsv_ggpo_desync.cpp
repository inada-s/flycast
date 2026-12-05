// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include <xxhash.h>

#include <cstring>

#include "gdxsv.h"
#include "gdxsv_ggpo_hooks.h"
#include "hw/sh4/sh4_mem.h"
#include "log/Log.h"

GdxsvGgpoDesync gdxsv_ggpo_desync;

namespace {
// Disc 2 player work blocks (0x0c3d1cd4 + 0x2000 * player). Only fields every peer computes the
// same: other bytes of a block depend on the peer's own player and team (camera, lock-on, radar).
constexpr u32 kPlayerWorkOffset = 0x3d1cd4;
constexpr u32 kPlayerWorkStride = 0x2000;
constexpr u32 kActorPosition = 0x20;  // float x, y, z
constexpr u32 kActorHp = 0x180;		  // s16 max HP, s16 HP left
struct Field {
	u32 offset;
	u32 size;
};
constexpr Field kFields[] = {{kActorPosition, 12}, {kActorHp, 4}};

u32 HashPlayers() {
	u8 buf[4 * (12 + 4)];
	u8* p = buf;
	for (u32 player = 0; player < 4; player++) {
		for (const Field& f : kFields) {
			memcpy(p, &mem_b[kPlayerWorkOffset + player * kPlayerWorkStride + f.offset], f.size);
			p += f.size;
		}
	}
	return (u32)XXH3_64bits(buf, sizeof(buf)) & 0xffffff;
}
constexpr int kSampleInterval = 16;
// Beyond GGPO's rollback window (MAX_PREDICTION_FRAMES): a sample this old is final.
constexpr int kFinalAfter = 16;

// 0 = no sample. Unique within the sample ring, which spans far fewer than 255 intervals.
u8 TagOf(int frame) { return (u8)(frame / kSampleInterval % 255 + 1); }

const GdxsvGgpoDesync::Sample* FinalSample(const GdxsvGgpoDesync& d, u8 tag, int frame) {
	for (const auto& s : d.samples)
		if (0 < s.frame && TagOf(s.frame) == tag && s.frame + kFinalAfter <= frame) return &s;
	return nullptr;
}
}  // namespace

void gdxsv_ggpo_desync_reset(int localPlayer) {
	GdxsvGgpoDesync& d = gdxsv_ggpo_desync;
	d = GdxsvGgpoDesync{};
	for (auto& s : d.samples) s.frame = -1;
	d.firstMismatch.fill(-1);
	d.localPlayer = localPlayer;
}

void gdxsv_ggpo_desync_saved(int frame) {
	GdxsvGgpoDesync& d = gdxsv_ggpo_desync;
	if (!gdxsv_ggpo_state.useExInput || gdxsv.Disk() != 2 || frame <= 0) return;
	if (frame % kSampleInterval != 0) return;
	auto& s = d.samples[frame / kSampleInterval % d.samples.size()];
	s.frame = frame;
	s.hash = HashPlayers();
}

// The field changes only with an input that differs anyway: a field change alone would make every
// peer's prediction of this input miss.
void gdxsv_ggpo_desync_local_input(int frame, u8* input, int size) {
	GdxsvGgpoDesync& d = gdxsv_ggpo_desync;
	if (size < GdxsvGgpoDesync::kFieldSize || GdxsvGgpoDesync::kMaxInputSize < size) return;
	const int head = size - GdxsvGgpoDesync::kFieldSize;
	u8* field = input + head;
	memcpy(field, d.sent.data() + head, GdxsvGgpoDesync::kFieldSize);
	if (memcmp(input, d.sent.data(), head) != 0) {
		const int sampleFrame = (frame - kFinalAfter) / kSampleInterval * kSampleInterval;
		if (const auto* s = FinalSample(d, TagOf(sampleFrame), frame); s && s->frame == sampleFrame) {
			const u32 value = TagOf(s->frame) | s->hash << 8;
			memcpy(field, &value, sizeof(value));
		}
		memcpy(d.sent.data(), input, size);
	}

	for (int p = 0; p < (int)d.received.size(); p++) {
		const u32 r = d.received[p];
		const u8 tag = r & 0xff;
		if (tag == 0 || tag == d.checkedTag[p]) continue;
		const auto* s = FinalSample(d, tag, frame);
		if (!s) continue;
		d.checkedTag[p] = tag;
		d.compared++;
		const u32 theirs = r >> 8;
		if (s->hash == theirs) continue;
		d.mismatched++;
		if (d.firstMismatch[p] < 0) {
			d.firstMismatch[p] = s->frame;
			WARN_LOG(NETWORK, "GGPO desync: player %d frame %d hash %06x, local %06x", p + 1, s->frame, theirs, s->hash);
		}
	}
}

void gdxsv_ggpo_desync_remote_input(int player, const u8* field) {
	GdxsvGgpoDesync& d = gdxsv_ggpo_desync;
	if (player < 0 || (int)d.received.size() <= player || player == d.localPlayer) return;
	u32 value;
	memcpy(&value, field, sizeof(value));
	if (value & 0xff) d.received[player] = value;
}

void gdxsv_ggpo_desync_session_stop() {
	const GdxsvGgpoDesync& d = gdxsv_ggpo_desync;
	if (gdxsv_ggpo_state.useExInput) NOTICE_LOG(NETWORK, "GGPO desync check: compared %d, mismatched %d", d.compared, d.mismatched);
}
