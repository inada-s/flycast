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
// certificate's public key matches one of the pins; the chain is not checked.
class GdxsvTlsSession {
   public:
	GdxsvTlsSession();
	~GdxsvTlsSession();

	// Blocking: the socket must still be blocking.
	bool Handshake(sock_t sock, const std::string& host, const std::vector<GdxsvTlsPin>& pins, int timeout_ms);
	// Non-blocking after the socket is: 0 = nothing yet, -1 = closed or failed.
	int Recv(char* buf, int len);
	int Send(const char* buf, int len);
	bool Pending(sock_t sock) const;

   private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};
