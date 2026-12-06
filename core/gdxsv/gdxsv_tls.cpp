// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gdxsv_tls.h"

#include <chrono>
#include <cstring>
#include <mutex>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include "log/Log.h"

#ifndef _WIN32
#include <sys/ioctl.h>
#endif

namespace {

int hexValue(char c) {
	if ('0' <= c && c <= '9') return c - '0';
	if ('a' <= c && c <= 'f') return c - 'a' + 10;
	if ('A' <= c && c <= 'F') return c - 'A' + 10;
	return -1;
}

bool waitSocket(sock_t sock, bool write, int timeout_ms) {
	fd_set set;
	FD_ZERO(&set);
	FD_SET(sock, &set);
	timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
	return select((int)sock + 1, write ? nullptr : &set, write ? &set : nullptr, nullptr, &tv) > 0;
}

}  // namespace

bool gdxsv_tls_parse_pin(const std::string& hex, GdxsvTlsPin& pin) {
	if (hex.size() != pin.size() * 2) return false;
	for (size_t i = 0; i < pin.size(); i++) {
		int hi = hexValue(hex[i * 2]), lo = hexValue(hex[i * 2 + 1]);
		if (hi < 0 || lo < 0) return false;
		pin[i] = u8(hi << 4 | lo);
	}
	return true;
}

struct GdxsvTlsSession::Impl {
	mbedtls_ssl_context ssl;
	mbedtls_ssl_config conf;
	mbedtls_entropy_context entropy;
	mbedtls_ctr_drbg_context drbg;
	sock_t sock = INVALID_SOCKET;

	static int BioSend(void* ctx, const unsigned char* buf, size_t len) {
		auto* self = static_cast<Impl*>(ctx);
		int n = ::send(self->sock, reinterpret_cast<const char*>(buf), (int)len, 0);
		if (n >= 0) return n;
		int e = get_last_error();
		if (e == L_EAGAIN || e == L_EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_WRITE;
		return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
	}

	static int BioRecv(void* ctx, unsigned char* buf, size_t len) {
		auto* self = static_cast<Impl*>(ctx);
		int n = ::recv(self->sock, reinterpret_cast<char*>(buf), (int)len, 0);
		if (n >= 0) return n;
		int e = get_last_error();
		if (e == L_EAGAIN || e == L_EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_READ;
		return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
	}

	static bool KeyPinned(const mbedtls_x509_crt* crt, const std::vector<GdxsvTlsPin>& pins) {
		unsigned char der[1024];
		int len = mbedtls_pk_write_pubkey_der(const_cast<mbedtls_pk_context*>(&crt->pk), der, sizeof(der));
		if (len <= 0) return false;
		GdxsvTlsPin got{};
		if (mbedtls_sha256(der + sizeof(der) - len, len, got.data(), 0) != 0) return false;
		for (const auto& pin : pins) {
			if (pin == got) return true;
		}
		return false;
	}

	// A pinned server key is accepted as is. A pinned key further up the chain
	// must have signed the server certificate: the CA certificate is public, so
	// sending it proves nothing. Expiry is not checked.
	const char* PeerChainError(const std::vector<GdxsvTlsPin>& pins) {
		const mbedtls_x509_crt* chain = mbedtls_ssl_get_peer_cert(&ssl);
		if (chain == nullptr) return "no certificate";
		if (KeyPinned(chain, pins)) return nullptr;
		for (const mbedtls_x509_crt* c = chain->next; c; c = c->next) {
			if (!KeyPinned(c, pins)) continue;
			mbedtls_x509_crt anchor;
			mbedtls_x509_crt_init(&anchor);
			u32 flags = 0;
			int ret = mbedtls_x509_crt_parse_der(&anchor, c->raw.p, c->raw.len);
			if (ret == 0)
				ret = mbedtls_x509_crt_verify(const_cast<mbedtls_x509_crt*>(chain), &anchor, nullptr, nullptr, &flags, nullptr, nullptr);
			mbedtls_x509_crt_free(&anchor);
			if ((ret == 0 || flags != 0) && (flags & ~(MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE)) == 0) return nullptr;
			return "pinned certificate did not sign the server certificate";
		}
		return "server key is not pinned";
	}
};

GdxsvTlsSession::GdxsvTlsSession() : impl_(new Impl) {
	mbedtls_ssl_init(&impl_->ssl);
	mbedtls_ssl_config_init(&impl_->conf);
	mbedtls_entropy_init(&impl_->entropy);
	mbedtls_ctr_drbg_init(&impl_->drbg);
}

GdxsvTlsSession::~GdxsvTlsSession() {
	mbedtls_ssl_free(&impl_->ssl);
	mbedtls_ssl_config_free(&impl_->conf);
	mbedtls_ctr_drbg_free(&impl_->drbg);
	mbedtls_entropy_free(&impl_->entropy);
}

bool GdxsvTlsSession::Handshake(sock_t sock, const std::string& host, const std::vector<GdxsvTlsPin>& pins, int timeout_ms) {
	static std::once_flag psa_once;
	static psa_status_t psa_status;
	std::call_once(psa_once, [] { psa_status = psa_crypto_init(); });
	if (psa_status != PSA_SUCCESS) {
		WARN_LOG(COMMON, "TLS: psa_crypto_init %d", (int)psa_status);
		return false;
	}

	auto& s = *impl_;
	s.sock = sock;
	int ret = mbedtls_ctr_drbg_seed(&s.drbg, mbedtls_entropy_func, &s.entropy, nullptr, 0);
	if (ret == 0)
		ret = mbedtls_ssl_config_defaults(&s.conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
	if (ret != 0) {
		WARN_LOG(COMMON, "TLS: setup %d", ret);
		return false;
	}
	// The pin check after the handshake is the only certificate check.
	mbedtls_ssl_conf_authmode(&s.conf, MBEDTLS_SSL_VERIFY_NONE);
	mbedtls_ssl_conf_min_tls_version(&s.conf, MBEDTLS_SSL_VERSION_TLS1_2);
	mbedtls_ssl_conf_rng(&s.conf, mbedtls_ctr_drbg_random, &s.drbg);
	ret = mbedtls_ssl_setup(&s.ssl, &s.conf);
	if (ret == 0) ret = mbedtls_ssl_set_hostname(&s.ssl, host.c_str());
	if (ret != 0) {
		WARN_LOG(COMMON, "TLS: ssl setup %d", ret);
		return false;
	}
	mbedtls_ssl_set_bio(&s.ssl, &s, Impl::BioSend, Impl::BioRecv, nullptr);

	set_non_blocking(sock);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	while ((ret = mbedtls_ssl_handshake(&s.ssl)) != 0) {
		const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
		if ((ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) || left <= 0) {
			WARN_LOG(COMMON, "TLS: handshake failed %d", ret);
			return false;
		}
		waitSocket(sock, ret == MBEDTLS_ERR_SSL_WANT_WRITE, (int)left);
	}
	if (const char* err = s.PeerChainError(pins)) {
		WARN_LOG(COMMON, "TLS: %s", err);
		return false;
	}
	NOTICE_LOG(COMMON, "TLS: %s %s", mbedtls_ssl_get_version(&s.ssl), mbedtls_ssl_get_ciphersuite(&s.ssl));
	return true;
}

int GdxsvTlsSession::Recv(char* buf, int len) {
	int n = mbedtls_ssl_read(&impl_->ssl, reinterpret_cast<unsigned char*>(buf), len);
	if (n > 0) return n;
	if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE || n == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) return 0;
	WARN_LOG(COMMON, "TLS: read %d", n);
	return -1;
}

int GdxsvTlsSession::Send(const char* buf, int len) {
	int sent = 0;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (sent < len) {
		int n = mbedtls_ssl_write(&impl_->ssl, reinterpret_cast<const unsigned char*>(buf + sent), len - sent);
		if (n > 0) {
			sent += n;
			continue;
		}
		if ((n != MBEDTLS_ERR_SSL_WANT_WRITE && n != MBEDTLS_ERR_SSL_WANT_READ) || deadline < std::chrono::steady_clock::now()) {
			WARN_LOG(COMMON, "TLS: write %d", n);
			return -1;
		}
		waitSocket(impl_->sock, n == MBEDTLS_ERR_SSL_WANT_WRITE, 100);
	}
	return sent;
}

bool GdxsvTlsSession::Pending(sock_t sock) const {
	if (mbedtls_ssl_get_bytes_avail(&impl_->ssl) > 0 || mbedtls_ssl_check_pending(&impl_->ssl)) return true;
	u_long n = 0;
#ifndef _WIN32
	ioctl(sock, FIONREAD, &n);
#else
	ioctlsocket(sock, FIONREAD, &n);
#endif
	return n > 0;
}
