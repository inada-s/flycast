#include "gdxsv_backend_tcp.h"

#include <algorithm>
#include <cctype>

#include "gdx_rpc.h"
#include "gdxsv.h"
#include "libs.h"
#include "cfg/option.h"

void GdxsvBackendTcp::Reset() {
	tcp_client_.Close();
	rx_msg_reader_.Clear();
	tx_msg_reader_.Clear();
	recv_buf_.clear();
	lbs_packet_filter_ = nullptr;
	lbs_sent_observer_ = nullptr;
}

namespace {

const char *const kDefaultLobbyHost = "lbs.gdxsv.net";
constexpr int kLobbyTlsPort = 9886;
// SHA-256 of the SubjectPublicKeyInfo of the default lobby's CA and backup CA
// (infra/lbs/gen-lobby-tls-key.sh in gdxsv).
const char *const kDefaultLobbyPins[] = {
	"285100f98ea786817f04585f7da1c1691c9efaaee2863e88977f89a6635cd0b6",
	"5294fb8e56c67fc44d40cebb08b677a3b1c9234676ae7d7a187c2feb043c49f7",
};

bool isDefaultLobby(const std::string &host) {
	const std::string name = kDefaultLobbyHost;
	return host.size() == name.size() &&
		   std::equal(host.begin(), host.end(), name.begin(), [](char a, char b) { return std::tolower((u8)a) == b; });
}

struct LobbyTls {
	std::vector<GdxsvTlsPin> pins;
	int port = 0;
};

LobbyTls lobbyTlsFor(const std::string &host) {
	LobbyTls tls;
	const std::string pin_option = config::loadStr("gdxsv", "LobbyTlsPin", "");
	if (!pin_option.empty()) {
		GdxsvTlsPin pin{};
		if (gdxsv_tls_parse_pin(pin_option, pin))
			tls.pins.push_back(pin);
		else
			WARN_LOG(COMMON, "LobbyTlsPin: not 64 hex digits");
	} else if (isDefaultLobby(host)) {
		for (const char *hex : kDefaultLobbyPins) {
			GdxsvTlsPin pin{};
			if (gdxsv_tls_parse_pin(hex, pin)) tls.pins.push_back(pin);
		}
	} else {
		return tls;
	}
	tls.port = config::loadInt("gdxsv", "LobbyTlsPort", kLobbyTlsPort);
	return tls;
}

}  // namespace

bool GdxsvBackendTcp::Connect(const std::string &host, u16 port) {
	const LobbyTls tls = lobbyTlsFor(host);
	const bool use_tls = tls.port != 0;
	const int connect_port = use_tls ? tls.port : port;
	bool ok = tcp_client_.Connect(host.c_str(), connect_port);
	if (!ok) {
		WARN_LOG(COMMON, "Failed to connect with TCP %s:%d\n", host.c_str(), connect_port);
		return false;
	}
	if (use_tls && (tls.pins.empty() || !tcp_client_.StartTls(tls.pins))) {
		WARN_LOG(COMMON, "Lobby TLS failed %s:%d", host.c_str(), connect_port);
		tcp_client_.Close();
		return false;
	}
	lobby_port_ = port;

	tcp_client_.SetNonBlocking();
	rx_msg_reader_.Clear();
	tx_msg_reader_.Clear();
	recv_buf_.clear();
	return true;
}

bool GdxsvBackendTcp::IsConnected() const { return tcp_client_.IsConnected(); }

void GdxsvBackendTcp::Close() { tcp_client_.Close(); }

int GdxsvBackendTcp::Send(const std::vector<u8> &packet) { return tcp_client_.Send((const char *)packet.data(), packet.size()); }

const std::string &GdxsvBackendTcp::LocalIP() const { return tcp_client_.local_ip(); }

const std::string &GdxsvBackendTcp::RemoteHost() const { return tcp_client_.host(); }

const int GdxsvBackendTcp::RemotePort() const { return lobby_port_; }

u32 GdxsvBackendTcp::OnSockRead(u32 addr, u32 size) {
	int n = std::min<u32>(recv_buf_.size(), size);
	for (int i = 0; i < n; ++i) {
		gdxsv_WriteMem8(addr + i, recv_buf_.front());
		recv_buf_.pop_front();
	}
	return n;
}

u32 GdxsvBackendTcp::OnSockWrite(u32 addr, u32 size) {
	for (int i = 0; i < size; ++i) {
		tx_msg_reader_.Write(gdxsv_ReadMem8(addr + i));
	}

	while (tx_msg_reader_.Read(lbs_msg_)) {
		if (lbs_sent_observer_) lbs_sent_observer_(lbs_msg_);
		std::vector<u8> v;
		lbs_msg_.Serialize(v);
		tcp_client_.Send(reinterpret_cast<const char *>(v.data()), v.size());
	}

	return size;
}

u32 GdxsvBackendTcp::OnSockPoll() {
	// Left unread, not dropped: the game needs every message in order.
	constexpr size_t kMaxStagedBytes = 1 << 20;
	if (recv_buf_.size() < kMaxStagedBytes && tcp_client_.ReadableSize()) {
		u8 buf[InetBufSize];
		int n = tcp_client_.Recv(reinterpret_cast<char *>(buf), InetBufSize);
		if (0 < n) {
			rx_msg_reader_.Write(reinterpret_cast<char *>(buf), n);

			while (rx_msg_reader_.Read(lbs_msg_)) {
				if (lbs_packet_filter_ && !lbs_packet_filter_(lbs_msg_))
					continue;
				Stage(lbs_msg_);
			}
		}
	}

	return recv_buf_.size();
}

void GdxsvBackendTcp::Inject(const LbsMessage &msg) {
	if (lbs_packet_filter_ && !lbs_packet_filter_(msg))
		return;
	LbsMessage staged = msg;
	Stage(staged);
}

void GdxsvBackendTcp::Stage(LbsMessage &msg) {
	// The guest reader assumes exact reads and has a 768-byte body
	// buffer (disc 2 0x0c3a9bdc, disc 1 0x0c30e49c). Keep staging
	// complete messages, and reject oversize bodies before exposing
	// their header to the guest. Host-only messages (e.g. protobuf
	// patches) were handled by the filter.
	if ((gdxsv.Disk() == 1 || gdxsv.Disk() == 2) && msg.body.size() > 768) {
		WARN_LOG(COMMON, "LBS: oversized guest reply command=%04x size=%zu",
			msg.command, msg.body.size());
		msg.body.clear();
		msg.body_size = 0;
		msg.status = LbsMessage::StatusError;
	}
	msg.Serialize(recv_buf_);
}
