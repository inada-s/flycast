/* -----------------------------------------------------------------------
 * GGPO.net (http://ggpo.net)  -  Copyright 2009 GroundStorm Studios, LLC.
 *
 * Use of this software is governed by the MIT license that can be found
 * in the LICENSE file.
 */

#ifndef _UDP_PROTO_H_
#define _UDP_PROTO_H_

#include "ggpo_poll.h"
#include "udp.h"
#include "udp_msg.h"
#include "game_input.h"
#include "timesync.h"
#include "ggponet.h"
#include "ring_buffer.h"
#include <atomic> // gdxsv
#include <vector>
#include <mutex>

class UdpProtocol : public IPollSink
{
public:
   struct Stats {
      int                 ping;
      int                 remote_frame_advantage;
      int                 local_frame_advantage;
      int                 send_queue_len;
      Udp::Stats          udp;
   };

   struct Event {
      enum Type {
         Unknown = -1,
         Connected,
         Synchronizing,
         Synchronzied,
         Input,
         Disconnected,
         NetworkInterrupted,
         NetworkResumed,
		 AppData,
      };

      Type      type;
      union {
         struct {
            GameInput   input;
         } input;
         struct {
            int         total;
            int         count;
         } synchronizing;
         struct {
            int         disconnect_timeout;
         } network_interrupted;
         struct {
        	 bool spectators;
        	 int size;
        	 uint8 data[MAX_APPDATA_SIZE];
         } app_data;
      } u;

      Event(Type t = Unknown) : type(t) { }
   };

public:
   virtual bool OnLoopPoll(void *cookie);

public:
   UdpProtocol();
   virtual ~UdpProtocol();

   void Init(Udp *udp, Poll &p, int queue, char *ip, u_short port, bool relay, UdpMsg::connect_status *status);

   void Synchronize();
   bool GetPeerConnectStatus(int id, int *frame);
   bool IsInitialized() { return _udp != NULL; }
   bool IsSynchronized() { return _current_state == Running; }
   bool IsRunning() { return _current_state == Running; }
   void SendInput(GameInput &input);
   void SendInputAck();
   bool HandlesMsg(sockaddr_storage& from, UdpMsg *msg);
   // gdxsv: on the network thread, NetMutex held: answers a QualityReport and times a QualityReply as soon as
   // the packet is read, not at the next poll of the game thread.
   void OnReceived(UdpMsg *msg, int len);
   void PumpSendQueue(); // gdxsv: public, also called on the network thread
   void OnMsg(UdpMsg *msg, int len);
   void Disconnect();
   void SendAppData(const void *data, int len, bool spectators);
   void SendUnmanagedMsg(UdpMsg* msg, int len, const sockaddr_storage &from);
   bool IsPeerAddress(const sockaddr_storage &addr) const { return SameAddress(_peer_addr, addr); }
   bool IsDirectPeer(const sockaddr_storage &addr); // gdxsv
   void UseRelayServer(const sockaddr_storage &server, int index);
   static bool SameAddress(const sockaddr_storage &a, const sockaddr_storage &b);
  
   void GetNetworkStats(struct GGPONetworkStats *stats);
   bool GetEvent(UdpProtocol::Event &e);
   void GGPONetworkStats(Stats *stats);
   void SetLocalFrameNumber(int num, int input_delay);
   void SetLocalPlayerQueue(int queue);
   int RecommendFrameDelay();
   void SetVerificationData(const void *verification, int verification_size) {
	   ASSERT(verification_size <= MAX_VERIFICATION_SIZE);
	   this->verification.resize(verification_size);
	   memcpy(&this->verification[0], verification, verification_size);
   }

   void SetDisconnectTimeout(int timeout);
   void SetDisconnectNotifyStart(int timeout);
   void SetInputQueueRoom(int room) { _input_queue_room = room; } // gdxsv: OnInput queues no more input events than the remote input queue takes

protected:
   enum State {
      Syncing,
      Synchronzied,
      Running,
      Disconnected
   };
   struct QueueEntry {
      int         queue_time;
      sockaddr_storage dest_addr;
      UdpMsg      *msg;
      int         send_delay;  /* with GGPO_NETWORK_JITTER: delay drawn once when queued */

      QueueEntry() {}
      QueueEntry(int time, sockaddr_storage &dst, UdpMsg *m, int delay = 0) : queue_time(time), dest_addr(dst), msg(m), send_delay(delay) { }
   };

   bool CreateSocket(int retries);
   void UpdateNetworkStats(void);
   void QueueEvent(const UdpProtocol::Event &evt);
   void ClearSendQueue(void);
   void LogMsg(const char *prefix, UdpMsg *msg);
   void CountMalformedDrop();
   void LogEvent(const char *prefix, const UdpProtocol::Event &evt);
   void SendSyncRequest();
   void SendMsg(UdpMsg *msg, sockaddr_storage* to = nullptr);
   // gdxsv: PumpSendQueue moved to public
   void SendPendingOutput();
   bool OnInvalid(UdpMsg *msg, int len);
   bool OnSyncRequest(UdpMsg *msg, int len);
   bool OnSyncReply(UdpMsg *msg, int len);
   bool OnInput(UdpMsg *msg, int len);
   bool OnInputAck(UdpMsg *msg, int len);
   bool OnQualityReport(UdpMsg *msg, int len);
   bool OnQualityReply(UdpMsg *msg, int len);
   bool OnKeepAlive(UdpMsg *msg, int len);
   bool OnAppData(UdpMsg *msg, int len);

protected:
   /*
    * Network transmission information
    */
   Udp            *_udp;
   sockaddr_storage _peer_addr;
   socklen_t      _peer_addr_len;
   uint16         _magic_number;
   int            _local_player_queue;
   int            _queue;
   bool           _relay;
   int            _relay_server_idx; /* index of the relay server _relay goes through, -1 if a peer or none */
   uint16         _remote_magic_number;
   bool           _connected;
   int            _send_latency;
   int            _jam_latency;
   bool           _enable_jam;
   int            _oop_percent;
   int            _send_jitter;      /* GGPO_NETWORK_JITTER: each packet waits GGPO_NETWORK_DELAY + 0..this ms */
   int            _loss_percent;     /* GGPO_NETWORK_LOSS: percent of packets dropped instead of sent */
   int            _loss_packets;     /* packets that went through the GGPO_NETWORK_LOSS draw, and the dropped ones */
   int            _loss_drops;
   int            _test_log;         /* GGPO_TEST_LOG: count relay and malformed drops for gdxsv_tests/rollback */
   int            _relay_drops;
   int            _malformed_drops;
   struct {
      int         send_time;
      sockaddr_storage dest_addr;
      UdpMsg*     msg;
   }              _oo_packet;
   RingBuffer<QueueEntry, 64> _send_queue;
   std::mutex     _send_mutex;

   std::vector<uint8> verification;

   /*
    * Stats
    */
   // gdxsv: atomic, written on the network thread (OnReceived, SendMsg) and read on the game thread.
   std::atomic<int> _round_trip_time;
   std::atomic<int> _smooth_round_trip_time;
   std::atomic<int> _packets_sent;
   std::atomic<int> _bytes_sent;
   int            _kbps_sent;
   int            _stats_start_time;
   int            _recv_packet_loss;
   std::atomic<int> _send_packet_loss; // gdxsv: atomic, see above
   std::atomic<uint32> _pings_sent[2]; // gdxsv
   std::atomic<int> _input_queue_room; // gdxsv

   /*
    * The state machine
    */
   UdpMsg::connect_status *_local_connect_status;
   UdpMsg::connect_status _peer_connect_status[UDP_MSG_MAX_PLAYERS];

   State          _current_state;
   union {
      struct {
         uint32   roundtrips_remaining;
         uint32   random;
      } sync;
      struct {
         uint32   last_quality_report_time;
         uint32   last_network_stats_interval;
         uint32   last_input_packet_recv_time;
      } running;
   } _state;

   /*
    * Fairness.
    */
   int               _local_frame_advantage;
   int               _remote_frame_advantage;

   /*
    * Packet loss...
    */
   RingBuffer<GameInput, 64>  _pending_output;
   GameInput                  _last_received_input;
   GameInput                  _last_sent_input;
   GameInput                  _last_acked_input;
   std::atomic<unsigned int>  _last_send_time; // gdxsv: atomic, set by SendMsg on the network thread
   unsigned int               _last_recv_time;
   unsigned int               _shutdown_timeout;
   unsigned int               _disconnect_event_sent;
   unsigned int               _disconnect_timeout;
   unsigned int               _disconnect_notify_start;
   bool                       _disconnect_notify_sent;

   uint16                     _next_send_seq;
   uint16                     _next_recv_seq;

   /*
    * Rift synchronization.
    */
   TimeSync                   _timesync;

   /*
    * Event queue
    */
   static constexpr int EVENT_QUEUE_SIZE = 64; // gdxsv
   RingBuffer<UdpProtocol::Event, EVENT_QUEUE_SIZE>  _event_queue; // gdxsv
};

#endif
