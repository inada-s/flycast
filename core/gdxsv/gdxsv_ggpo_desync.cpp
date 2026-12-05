// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include <xxhash.h>

#include <cstring>

#include "gdxsv.h"
#include "gdxsv_ggpo_hooks.h"
#include "hw/sh4/sh4_mem.h"
#include "log/Log.h"
#include "ui/gui.h"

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

u16 HashPlayers() {
	u8 buf[4 * (12 + 4)];
	u8* p = buf;
	for (u32 player = 0; player < 4; player++) {
		for (const Field& f : kFields) {
			memcpy(p, &mem_b[kPlayerWorkOffset + player * kPlayerWorkStride + f.offset], f.size);
			p += f.size;
		}
	}
	return (u16)XXH3_64bits(buf, sizeof(buf));
}
constexpr int kSampleInterval = 32;
// Beyond GGPO's rollback window (MAX_PREDICTION_FRAMES): a sample this old is final.
constexpr int kFinalAfter = 16;
constexpr u32 kValid = 0x80000000u;
constexpr int kTagBits = 15;

u32 TagOf(int frame) { return (u32)(frame / kSampleInterval) & ((1u << kTagBits) - 1); }

u32 Encode(const GdxsvGgpoDesync::Sample& s) { return kValid | TagOf(s.frame) << 16 | s.hash; }

void Compare(GdxsvGgpoDesync& d, int player, u32 received) {
	const u32 tag = received >> 16 & ((1u << kTagBits) - 1);
	for (const auto& s : d.samples) {
		if (s.frame < 0 || TagOf(s.frame) != tag) continue;
		d.compared++;
		if (s.hash == (received & 0xffff)) return;
		d.mismatched++;
		WARN_LOG(NETWORK, "GGPO desync: player %d frame %d hash %04x, local %04x", player + 1, s.frame, received & 0xffff, s.hash);
		if (!d.notified) {
			d.notified = true;
			char msg[64];
			snprintf(msg, sizeof(msg), "Desync detected (%dP)", player + 1);
			os_notify(msg, 5000);
		}
		return;
	}
}
}  // namespace

void gdxsv_ggpo_desync_reset(int localPlayer) {
	GdxsvGgpoDesync& d = gdxsv_ggpo_desync;
	d = GdxsvGgpoDesync{};
	for (auto& s : d.samples) s.frame = -1;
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

void gdxsv_ggpo_desync_local_input(int frame, u8* field) {
	GdxsvGgpoDesync& d = gdxsv_ggpo_desync;
	u32 value = 0;
	const int sampleFrame = (frame - kFinalAfter) / kSampleInterval * kSampleInterval;
	if (0 < sampleFrame) {
		const auto& s = d.samples[sampleFrame / kSampleInterval % d.samples.size()];
		if (s.frame == sampleFrame) value = Encode(s);
	}
	memcpy(field, &value, sizeof(value));

	for (int p = 0; p < (int)d.received.size(); p++) {
		const u32 r = d.received[p];
		if (!(r & kValid) || r == d.checked[p]) continue;
		const u32 tag = r >> 16 & ((1u << kTagBits) - 1);
		bool final = false;
		for (const auto& s : d.samples) final |= 0 <= s.frame && TagOf(s.frame) == tag && s.frame + kFinalAfter <= frame;
		if (!final) continue;
		d.checked[p] = r;
		Compare(d, p, r);
	}
}

void gdxsv_ggpo_desync_remote_input(int player, const u8* field) {
	GdxsvGgpoDesync& d = gdxsv_ggpo_desync;
	if (player < 0 || (int)d.received.size() <= player || player == d.localPlayer) return;
	u32 value;
	memcpy(&value, field, sizeof(value));
	if (value & kValid) d.received[player] = value;
}

void gdxsv_ggpo_desync_session_stop() {
	const GdxsvGgpoDesync& d = gdxsv_ggpo_desync;
	if (gdxsv_ggpo_state.useExInput) NOTICE_LOG(NETWORK, "GGPO desync check: compared %d, mismatched %d", d.compared, d.mismatched);
}
