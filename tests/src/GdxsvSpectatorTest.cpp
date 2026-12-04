#include <chrono>
#include <future>
#include <thread>

#include "gtest/gtest.h"
#include "gdxsv/gdxsv_network.h"
#include "gdxsv/gdxsv_spectator_downlink.h"
#include "gdxsv/gdxsv_spectator_uplink.h"

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// A loopback LBS that can deliberately drop packets and ACKs. The uplink
// uses its real UDP worker and protobuf parsing.
class SpectatorSocket {
public:
	~SpectatorSocket() {
		if (socket_ != INVALID_SOCKET) closesocket(socket_);
#ifdef _WIN32
		if (winsock_started_) WSACleanup();
#endif
	}
	bool Open() {
#ifdef _WIN32
		WSADATA data{};
		if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
		winsock_started_ = true;
#endif
		socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (socket_ == INVALID_SOCKET) return false;
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (bind(socket_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) return false;
		socklen_t size = sizeof(addr);
		if (getsockname(socket_, reinterpret_cast<sockaddr *>(&addr), &size) != 0) return false;
		port = ntohs(addr.sin_port);
		set_non_blocking(socket_);
		return true;
	}
	bool Receive(proto::MessageType type, proto::Packet *packet, int timeout_ms = 3000) {
		const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
		while (Clock::now() < deadline) {
			char buf[8192];
			peer_size = sizeof(peer);
			int n = static_cast<int>(recvfrom(socket_, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&peer), &peer_size));
			if (n > 0 && packet->ParseFromArray(buf, n) && packet->type() == type) return true;
			std::this_thread::sleep_for(1ms);
		}
		return false;
	}
	void Send(const proto::Packet &packet) {
		const auto bytes = packet.SerializeAsString();
		ASSERT_EQ(static_cast<int>(bytes.size()), sendto(socket_, bytes.data(), static_cast<int>(bytes.size()), 0,
			reinterpret_cast<sockaddr *>(&peer), peer_size));
	}
	void Ack(const proto::SpectatorInputAck &ack) {
		proto::Packet packet;
		packet.set_type(proto::SpectatorInputAckType);
		*packet.mutable_spectator_input_ack_data() = ack;
		Send(packet);
	}
	int port = 0;
	sockaddr_storage peer{};
	socklen_t peer_size = 0;
private:
	sock_t socket_ = INVALID_SOCKET;
#ifdef _WIN32
	bool winsock_started_ = false;
#endif
};

// Loopback TCP listener that reads one HTTP request and never answers it.
// Needs Winsock started (SpectatorSocket::Open).
class HttpListener {
public:
	~HttpListener() {
		CloseClient();
		if (listen_ != INVALID_SOCKET) closesocket(listen_);
	}
	bool Open() {
		listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (listen_ == INVALID_SOCKET) return false;
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (bind(listen_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) return false;
		if (listen(listen_, 4) != 0) return false;
		socklen_t size = sizeof(addr);
		if (getsockname(listen_, reinterpret_cast<sockaddr *>(&addr), &size) != 0) return false;
		port = ntohs(addr.sin_port);
		set_non_blocking(listen_);
		return true;
	}
	bool AcceptRequest(std::string *request) {
		const auto deadline = Clock::now() + 3s;
		while (client_ == INVALID_SOCKET && Clock::now() < deadline) {
			client_ = accept(listen_, nullptr, nullptr);
			if (client_ == INVALID_SOCKET) std::this_thread::sleep_for(1ms);
		}
		if (client_ == INVALID_SOCKET) return false;
		set_non_blocking(client_);
		request->clear();
		while (Clock::now() < deadline) {
			char buf[1024];
			const int n = static_cast<int>(recv(client_, buf, sizeof(buf), 0));
			if (n > 0) request->append(buf, n);
			if (request->find("\r\n\r\n") != std::string::npos) return true;
			if (n == 0) return false;
			std::this_thread::sleep_for(1ms);
		}
		return false;
	}
	void CloseClient() {
		if (client_ != INVALID_SOCKET) closesocket(client_);
		client_ = INVALID_SOCKET;
	}
	int port = 0;
private:
	sock_t listen_ = INVALID_SOCKET;
	sock_t client_ = INVALID_SOCKET;
};

TEST(GdxsvSpectator, UplinkRetriesRoundsInOrderAndDrainsFinalResult) {
	SpectatorSocket server, wrong_sender;
	ASSERT_TRUE(server.Open());
	ASSERT_TRUE(wrong_sender.Open());
	GdxsvSpectatorUplink client;
	client.Start("127.0.0.1", server.port, "uplink", 42, false);
	client.PushRoundEvent(0, 123);
	client.PushRoundEvent(500, 456);
	proto::Packet packet;
	for (int attempt = 0; attempt < 2; ++attempt) {
		ASSERT_TRUE(server.Receive(proto::SpectatorRoundEventType, &packet));
		EXPECT_EQ(0, packet.spectator_round_event_data().frame());
		EXPECT_EQ(123u, packet.spectator_round_event_data().random_value());
	}
	proto::SpectatorInputAck ack;
	ack.set_battle_code("uplink");
	ack.add_round_event_ack(0);
	wrong_sender.peer = server.peer;
	wrong_sender.peer_size = server.peer_size;
	wrong_sender.Ack(ack); // A different UDP sender must not retire the first start.
	ASSERT_TRUE(server.Receive(proto::SpectatorRoundEventType, &packet));
	EXPECT_EQ(0, packet.spectator_round_event_data().frame());
	server.Ack(ack);
	ASSERT_TRUE(server.Receive(proto::SpectatorRoundEventType, &packet));
	EXPECT_EQ(500, packet.spectator_round_event_data().frame());
	ack.set_round_event_ack(0, 500);
	server.Ack(ack);

	client.PushInput(0, 999);
	client.PushRoundResult(0, 2, {1, 2, 3, 4});
	ASSERT_TRUE(server.Receive(proto::SpectatorRoundResultType, &packet)); // Drop this result.
	auto stopped = std::async(std::launch::async, [&] { client.Stop(true); });
	ASSERT_TRUE(server.Receive(proto::SpectatorRoundResultType, &packet));
	EXPECT_EQ(2, packet.spectator_round_result_data().round().win_team());
	// Drop its ACK as well: final drain must keep retrying without new input.
	ASSERT_TRUE(server.Receive(proto::SpectatorRoundResultType, &packet));
	ack.clear_round_event_ack();
	ack.add_round_result_ack(0);
	ack.set_ack_frame(100); // The shared log may be ahead via another participant.
	server.Ack(ack);
	ASSERT_EQ(std::future_status::ready, stopped.wait_for(1s));
	stopped.get();
}

TEST(GdxsvSpectator, FinalDrainIsBoundedWhenServerDoesNotAck) {
	SpectatorSocket server;
	ASSERT_TRUE(server.Open());
	GdxsvSpectatorUplink client;
	client.Start("127.0.0.1", server.port, "timeout", 42, false);
	client.PushRoundResult(0, 1, {});
	proto::Packet packet;
	ASSERT_TRUE(server.Receive(proto::SpectatorRoundResultType, &packet));
	const auto before = Clock::now();
	client.Stop(true);
	EXPECT_GE(Clock::now() - before, 1900ms);
	EXPECT_LT(Clock::now() - before, 3s);
}

TEST(GdxsvSpectator, WorkersCanStopAndRestartOnAnotherBattle) {
	SpectatorSocket server;
	ASSERT_TRUE(server.Open());
	HttpListener http;
	ASSERT_TRUE(http.Open());
	GdxsvSpectatorDownlink downlink;
	GdxsvSpectatorUplink uplink;
	proto::Packet packet;
	for (int i = 0; i < 20; ++i) {
		const auto battle = "restart-" + std::to_string(i);
		downlink.Start("http://127.0.0.1:" + std::to_string(http.port), battle, 0);
		std::string request;
		ASSERT_TRUE(http.AcceptRequest(&request));
		EXPECT_NE(std::string::npos, request.find("battle_code=" + battle + "&")) << request;
		downlink.Stop(); // The response is still pending: Stop must abort the GET.
		http.CloseClient();
		uplink.Start("127.0.0.1", server.port, battle, 42, false);
		uplink.PushRoundEvent(0, i);
		ASSERT_TRUE(server.Receive(proto::SpectatorRoundEventType, &packet));
		EXPECT_EQ(battle, packet.spectator_round_event_data().battle_code());
		uplink.Stop();
	}
}
} // namespace
