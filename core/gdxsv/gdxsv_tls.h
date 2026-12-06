// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "types.h"
#include "network/net_platform.h"

using GdxsvTlsPin = std::array<u8, 32>;

// SHA-256 of the server's SubjectPublicKeyInfo (DER), 64 hex digits.
bool gdxsv_tls_parse_pin(const std::string& hex, GdxsvTlsPin& pin);

// TLS over a connected TCP socket. The server is accepted only when its
// certificate has a pinned key or is signed by a certificate it sends that has
// one; no CA store, host name or expiry check.
class GdxsvTlsSession {
   public:
	GdxsvTlsSession();
	~GdxsvTlsSession();

	// Leaves the socket non-blocking.
	bool Handshake(sock_t sock, const std::string& host, const std::vector<GdxsvTlsPin>& pins, int timeout_ms);
	// 0 = nothing yet, -1 = closed or failed.
	int Recv(char* buf, int len);
	int Send(const char* buf, int len);
	bool Pending(sock_t sock) const;

   private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};
