/**
 * td5_net.c -- Multiplayer protocol, lockstep sync
 *
 * Source port replacement for DXPlay (M2DX.dll).
 * Original used DirectPlay 4A (IDirectPlay4A). This implementation uses
 * ENet for transport with the same lockstep deterministic protocol:
 * only input bitmasks + frame dt are synced, no game-world replication.
 *
 * Protocol: 13 DXPTYPE message types (0-12), 16-entry ring buffer,
 * 4 Win32 events, worker thread dispatching via WaitForMultipleObjects.
 *
 * Key references:
 *   re/analysis/network-multiplayer-protocol.md
 *   re/analysis/multiplayer-lobby-state-machine.md
 */

#include "td5_net.h"
#include "td5_platform.h"
#include "td5_upnp.h"
#include "td5_track_registry.h"   /* custom-track identity for the net track check */
#include "td5_mods.h"             /* [round F FA] td5_mods_sim_hash in the join handshake */
#include "td5_mods_share.h"       /* [round G GB item 4] mod download for a refused player */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stddef.h>

/* ========================================================================
 * Win32 threading primitives (matches original M2DX.dll architecture)
 *
 * The original DXPlay used Win32 events + worker thread with
 * WaitForMultipleObjects. We preserve this architecture exactly.
 * ======================================================================== */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "td5_config.h"        /* [round F FA] TD5RE_NET_* reliability knobs */

/* ========================================================================
 * Constants
 * ======================================================================== */

#define NET_LOG "net"

/** Ring buffer: 16 entries, 0x244 bytes each (4B type + 4B size + 0x23C payload) */
#define RING_ENTRY_COUNT    TD5_NET_RING_BUFFER_SIZE   /* 16 */
#define RING_PAYLOAD_MAX    0x23C                       /* 572 bytes */
#define RING_ENTRY_SIZE     0x244                       /* 580 bytes total */
/** [round F FA, proto v6] Largest datagram the game sends or receives (the
 *  DXPSTART race config with the six nicknames is 4 + 680 bytes; the ring
 *  above only queues lobby messages, which stay <= RING_PAYLOAD_MAX). */
#define NET_MAX_DATAGRAM    1024

/** Per-frame message size on wire */
#define FRAME_MSG_SIZE      TD5_NET_FRAME_MSG_SIZE      /* 0x80 = 128 bytes */

/** [SEC] Bytes prepended to every lockstep DXPTYPE datagram: the per-session
 *  auth token envelope [4B token][message]. Control messages (magic-tagged)
 *  are NOT enveloped -- they lead with WS2_DISCOVERY_MAGIC instead. */
#define NET_TOKEN_SIZE      4

/** Timeout for lockstep barrier waits (ms) */
#define SYNC_TIMEOUT_MS     20000

/** Maximum sessions cached from enumeration */
#define MAX_ENUM_SESSIONS   50

/** Maximum connections (service providers) */
#define MAX_CONNECTIONS     16

/** UDP port used by the Winsock2 backend for game traffic */
#define WS2_GAME_PORT       37050

/** UDP port used for LAN session discovery broadcasts */
#define WS2_DISCOVERY_PORT  37051

/** Magic number for discovery protocol messages */
#define WS2_DISCOVERY_MAGIC 0x54443552  /* "TD5R" */

/** Discovery message types (game-socket control channel, magic-tagged) */
#define WS2_DISC_QUERY       1
#define WS2_DISC_ANNOUNCE    2
#define WS2_DISC_JOIN_REQ    3
#define WS2_DISC_JOIN_ACK    4
#define WS2_DISC_JOIN_NAK    5   /* host rejected the join (full / bad password) */
#define WS2_DISC_PING        6   /* host -> client RTT probe (token = send time) */
#define WS2_DISC_PONG        7   /* client -> host echo                          */
#define WS2_DISC_ROSTER_INFO 8   /* host -> all: per-slot names + latency        */
#define WS2_DISC_CAR_INFO    9   /* client -> host: my car/paint pick (S31)      */
/* [round G GB item 4, proto v8] mod download for a player refused for different mods.
 * Every message carries the download token the host put in that player's
 * JOIN_NAK(MODS); the host serves only that token's address:port, only in the lobby. */
#define WS2_DISC_MOD_LIST_REQ  10  /* client -> host: [token][first page][count]          */
#define WS2_DISC_MOD_LIST      11  /* host -> client: [token][page][npages][len][n][data] */
#define WS2_DISC_MOD_RANGE_REQ 12  /* client -> host: [token][mod][file][offset][chunks]  */
#define WS2_DISC_MOD_CHUNK     13  /* host -> client: [token][mod][file][offset][n][data] */

/** JOIN_NAK reason codes (also surfaced via td5_net_get_join_nak_reason). */
#define WS2_NAK_FULL         1
#define WS2_NAK_PASSWORD     2
#define WS2_NAK_VERSION      3   /* peer speaks a different TD5_NET_PROTO_VERSION */
#define WS2_NAK_TRACK        4   /* host's track resolves to something else here  */
#define WS2_NAK_KNOBS        5   /* [round F FA] different sim-affecting TD5RE_* knobs */
#define WS2_NAK_MODS         6   /* [round F FA] different race-affecting mods (td5_mods_sim_hash) */
#define WS2_NAK_REJOIN       7   /* [round G GB] a race runs and this player cannot rejoin it
                                  * (sub-reason in player_count: see td5_net_take_rejoin_refusal) */
#define WS2_ACK_REJOIN       0x524A4F4Eu  /* "RJON" in JOIN_ACK.game_type: you are rejoining a running race */

/* Worker thread event indices for WaitForMultipleObjects */
#define EVT_RECEIVE         0
#define EVT_STOP            1
#define EVT_COUNT           2   /* only Receive + Stop in the wait array */

/* ========================================================================
 * Ring Buffer Entry
 * ======================================================================== */

typedef struct RingEntry {
    uint32_t    msg_type;                   /* DXPTYPE 0-12 */
    uint32_t    msg_size;                   /* payload size in bytes */
    uint8_t     payload[RING_PAYLOAD_MAX];  /* message payload */
} RingEntry;

/* Static assert: RingEntry must be exactly RING_ENTRY_SIZE */
typedef char sa_ring_size[(sizeof(RingEntry) == RING_ENTRY_SIZE) ? 1 : -1];

/* ========================================================================
 * Session / Player Info
 * ======================================================================== */

typedef struct PlayerSlot {
    uint32_t    id;             /* unique player id (index-based for source port) */
    uint32_t    active;         /* 1 = occupied, 0 = empty */
    char        name[64];       /* player name */
} PlayerSlot;

typedef struct SessionInfo {
    char        name[64];
    uint32_t    max_players;
    uint32_t    player_count;
    uint32_t    game_type;
    uint32_t    seed;
    int         sealed;
} SessionInfo;

typedef struct EnumSession {
    char        name[64];
    uint32_t    player_count;
    uint32_t    max_players;
    uint32_t    game_type;
} EnumSession;

/* ========================================================================
 * Module State (mirrors original DXPlay globals)
 * ======================================================================== */

/* --- Core state --- */
static int          s_initialized;
static int          s_is_host;              /* g_isInDirectPlaySession (1=host) */
static int          s_is_client;            /* g_isDirectPlayClient (1=in session) */
static int          s_active;               /* g_isDirectPlaySyncActive */
static int          s_connection_lost;      /* bConnectionLost */

/* --- S10: connection-mode / port / UPnP state --- */
static int          s_conn_mode = TD5_NET_MODE_LAN;
static int          s_game_port = WS2_GAME_PORT;        /* bound host game port */
static int          s_enable_upnp;                      /* host requested UPnP  */
static int          s_upnp_status = TD5_NET_UPNP_IDLE;
static uint16_t     s_upnp_mapped_port;                 /* port we asked UPnP to open */
static char         s_status_text[192];                 /* UI host/connect status line */
static char         s_local_ip[64];                     /* our LAN IP (display)  */
static char         s_external_ip[64];                  /* IGD WAN IP (double-NAT check) */
static int          net_ip_is_private(const char *dotted); /* fwd: double-NAT test (def below) */
static uint32_t     s_last_beacon_ms;                   /* periodic LAN ANNOUNCE clock */

/* --- S10: client join handshake (game-socket JOIN_REQ -> JOIN_ACK) --- */
static char         s_local_player_name[64];
static int          s_join_pending;                     /* awaiting JOIN_ACK    */
static int          s_join_attempts;                    /* JOIN_REQ retries so far */
static uint32_t     s_join_last_ms;                     /* last JOIN_REQ send clock */

/* --- S10b: lobby session config + per-slot info (names + latency) --- */
static char         s_host_password[32];                /* host: required join pw ("" = open) */
static char         s_join_password[32];                /* client: pw to send on join         */
static int          s_join_nak_reason;                  /* last JOIN_NAK reason (WS2_NAK_*)    */
static int          s_slot_latency[TD5_NET_MAX_PLAYERS];/* per-slot RTT ms (-1 unknown)        */
static int          s_slot_rtt_hist[TD5_NET_MAX_PLAYERS][4]; /* [round G GB] last 4 RTT samples (-1 none) */
static unsigned     s_slot_rtt_n[TD5_NET_MAX_PLAYERS];
static int          s_slot_start_rtt[TD5_NET_MAX_PLAYERS];   /* [round G GB] DXPSTART -> ACK round trip */
static void         ls_set_config_delay(int d);
static int          net_pick_input_delay(void);
static char         s_slot_name[TD5_NET_MAX_PLAYERS][32];/* client-side roster names           */
static uint32_t     s_ping_last_ms;                     /* host: last PING broadcast clock     */
static uint32_t     s_roster_info_last_ms;              /* host: last ROSTER_INFO broadcast    */
/* [ITEM 3 2026-06-16] client: wall-clock of the last datagram seen from the
 * host. Lets the lobby detect an UNGRACEFUL host departure (process killed /
 * link dropped) where no DXPDISCONNECT arrives -- the host's 1 Hz ping +
 * roster-info keepalive stops, so a stale value means "host gone". 0 = none
 * seen yet (no watchdog until the first packet lands). */
static uint32_t     s_client_last_host_ms;
static uint32_t     s_session_token;                    /* [SEC] per-session token (0 = unknown) */

/* --- Session --- */
static SessionInfo  s_session;
static int          s_local_slot;           /* our slot index (0-5) */

/* --- Player roster --- */
static PlayerSlot   s_roster[TD5_NET_MAX_PLAYERS];
static int          s_player_count;

/* --- Enumerated sessions cache --- */
static EnumSession  s_enum_sessions[MAX_ENUM_SESSIONS];
static int          s_enum_session_count;

/* --- Connection (transport provider) cache --- */
static int          s_connection_count;
static int          s_selected_connection;

/* --- Ring buffer for received messages (16 entries) --- */
static RingEntry    s_ring[RING_ENTRY_COUNT];
static volatile LONG s_ring_write;          /* producer index (worker thread) */
static volatile LONG s_ring_read;           /* consumer index (game thread) */

/* --- Per-frame sync state --- */
static uint32_t     s_sync_sequence;        /* g_directPlaySyncSequence */
static uint32_t     s_player_sync_table[TD5_NET_MAX_PLAYERS]; /* received controlBits per slot */
static int          s_player_sync_received[TD5_NET_MAX_PLAYERS]; /* flag: input received this frame */
/* [#5 2026-06-19] Non-blocking lockstep state (render-decouple). Persist across
 * the poll calls within one round; reset at race start (and on resync). */
static int          s_nb_host_started = 0;   /* host: local input stored this round */
static int          s_nb_client_sent  = 0;   /* client: input sent, awaiting host broadcast */
static float        s_received_frame_dt;    /* frame dt from host broadcast */

/* --- Resync barrier state --- */
static volatile LONG s_sync_generation;     /* g_directPlaySyncGeneration */
static int          s_waiting_for_sync_barrier; /* g_isWaitingForSyncBarrier */
static int          s_waiting_for_frame_ack;    /* g_isWaitingForFrameAck */
static int          s_pending_ack_count;    /* g_directPlayPendingAckCount */
static int          s_expected_ack_count;   /* g_directPlayExpectedAckCount */

/* --- 4 Win32 Events (matching original M2DX.dll) --- */
static HANDLE       s_evt_receive;          /* g_hDirectPlayReceiveEvent */
static HANDLE       s_evt_stop;             /* g_hDirectPlayWorkerStopEvent */
static HANDLE       s_evt_frame_ack;        /* g_hDirectPlayFrameAckEvent */
static HANDLE       s_evt_sync;             /* g_hDirectPlaySyncEvent */

/* --- Worker thread --- */
static HANDLE       s_worker_thread;
static DWORD        s_worker_thread_id;

/* --- Outbound frame buffer (reused each tick) --- */
static TD5_NetFrame s_outbound_frame;

/* --- Transport layer send/receive function pointers --- */
/*
 * The transport abstraction allows swapping ENet, SDL_net, Winsock, etc.
 * For the initial implementation we define the interface; the actual
 * transport backend is plugged in at init time.
 *
 * transport_send:    send raw bytes to a player (id=0 means broadcast)
 * transport_receive: non-blocking receive into buffer, returns bytes read or 0
 */
typedef int (*TransportSendFn)(uint32_t target_id, const void *data, int size);
typedef int (*TransportRecvFn)(uint32_t *sender_id, void *buf, int buf_size);
typedef int (*TransportInitFn)(void);
typedef int (*TransportHostFn)(const char *name, int max_players);
typedef int (*TransportJoinFn)(int session_index);
typedef int (*TransportJoinDirectFn)(const char *host_ip, int game_port);
typedef int (*TransportEnumFn)(void);
typedef void (*TransportShutdownFn)(void);

static TransportSendFn       s_transport_send;
static TransportRecvFn       s_transport_recv;
static TransportInitFn       s_transport_init;
static TransportHostFn       s_transport_host;
static TransportJoinFn       s_transport_join;
static TransportJoinDirectFn s_transport_join_direct;
static TransportEnumFn       s_transport_enum;
static TransportShutdownFn   s_transport_shutdown;

/* --- Discovery protocol message (sent on WS2_DISCOVERY_PORT) --- */
#pragma pack(push, 1)
typedef struct DiscoveryMsg {
    uint32_t    magic;
    uint32_t    disc_type;
    char        session_name[64];   /* ANNOUNCE: session name; JOIN_REQ: player name */
    uint32_t    player_count;
    uint32_t    max_players;
    uint32_t    game_type;
    uint32_t    sealed;
    uint16_t    game_port;
    uint32_t    assigned_slot;
    uint32_t    assigned_id;
    uint32_t    has_password;        /* ANNOUNCE: 1 if the session needs a password */
    uint32_t    nak_reason;          /* JOIN_NAK: WS2_NAK_* */
    char        password[32];        /* JOIN_REQ: password the joiner supplies      */
    uint32_t    session_token;       /* JOIN_ACK: per-session auth token (host->client) */
    /* [NET PROTO PHASE 0 2026-08-19] Appended LAST on purpose: every field
     * above keeps its original offset, so a pre-versioning (v0) peer's
     * shorter packet still parses correctly up to here and we can answer it
     * with a real JOIN_NAK instead of dropping it on a size check and leaving
     * it to spin on "connecting" until it times out. */
    uint32_t    proto_version;       /* TD5_NET_PROTO_VERSION; absent => 0 */
    /* [round F FA, proto v3] JOIN_REQ: hash of the joiner's sim-affecting
     * TD5RE_* knobs (net_sim_knob_hash). Appended after proto_version, so a
     * v1/v2 peer's shorter packet still parses up to its version field. */
    uint32_t    sim_knob_hash;
    /* [round F FA, proto v4] JOIN_REQ: td5_mods_sim_hash() of the joiner (0 = no
     * race-affecting mod). JOIN_NAK(MODS): the host's td5_mods_sim_summary() rides
     * in session_name so the refused player sees which mods the host runs. */
    uint64_t    mods_hash;
} DiscoveryMsg;
/* Wire size of a v0 (pre-versioning) DiscoveryMsg -- everything before the
 * proto_version field. Receivers accept >= this and infer version 0. */
#define WS2_DISCOVERY_MSG_V0_SIZE ((int)offsetof(DiscoveryMsg, proto_version))
/* A packet this long carries proto_version (v1+). */
#define WS2_DISCOVERY_MSG_VER_SIZE ((int)offsetof(DiscoveryMsg, proto_version) + 4)

/* PING/PONG RTT probe (small; magic-tagged on the game socket). */
typedef struct CarInfoMsg {          /* S31: client announces its car pick */
    uint32_t    magic;
    uint32_t    disc_type;           /* WS2_DISC_CAR_INFO */
    uint32_t    slot;
    int32_t     car;
    int32_t     paint;
    int32_t     td6_color;          /* [S31] chosen TD6 body RGB (-1 = none) */
    /* [SECONDARY PAINT NET 2026-09-12, proto v2] appended; older builds are
     * rejected at the JOIN door by the proto-version check, but keep the
     * receiver size-tolerant (accept the v0 body, default these) for safety. */
    int32_t     td6_color2;         /* chosen TD6 secondary RGB (-1 = solid) */
    int32_t     td6_pattern;        /* paint pattern (0=SOLID..3=SPLIT) */
} CarInfoMsg;
/* Wire size of a pre-secondary-paint CarInfoMsg (through td6_color). Receivers
 * accept >= this and default the trailing two fields. */
#define WS2_CARINFO_MSG_V0_SIZE ((int)sizeof(CarInfoMsg) - 8)

typedef struct PingMsg {
    uint32_t    magic;
    uint32_t    disc_type;
    uint32_t    token;               /* host send timestamp (ms) echoed back */
} PingMsg;

/* Per-slot names + latency, broadcast by the host so every client can render the
 * lobby roster. Magic-tagged on the game socket. */
typedef struct RosterInfoMsg {
    uint32_t    magic;
    uint32_t    disc_type;
    uint32_t    active[TD5_NET_MAX_PLAYERS];
    uint32_t    latency_ms[TD5_NET_MAX_PLAYERS];
    char        names[TD5_NET_MAX_PLAYERS][32];
    uint32_t    host_slot;
    /* [round F FA item 3, proto v6] each slot's announced TD6 body colour
     * (CAR_INFO, -1 = none), so every lobby shows every player's colour */
    int32_t     td6_color[TD5_NET_MAX_PLAYERS];
} RosterInfoMsg;
#pragma pack(pop)

/* --- Winsock2 UDP backend state --- */
static SOCKET       s_ws2_socket = INVALID_SOCKET;

/* --- S31: race-config replication state ---------------------------------
 * s_race_config is armed on the host when it broadcasts DXPSTART (the same
 * bytes the clients get) and on clients when DXPSTART arrives. Consumers
 * (race schedule, InitRace seeding) gate on g_td5.network_active, so a
 * stale config from an earlier session cannot leak into local races. */
static TD5_NetRaceConfig s_race_config;
static int     s_race_config_valid = 0;
static volatile LONG s_race_config_seq = 0;  /* [SEC 2026-06-15] seqlock guarding
                                              * s_race_config across the worker
                                              * thread (writer) and game thread
                                              * (reader); odd = write in flight. */
static int32_t s_slot_car[TD5_NET_MAX_PLAYERS]   = { -1, -1, -1, -1, -1, -1 };
static int32_t s_slot_paint[TD5_NET_MAX_PLAYERS] = { 0 };
static int32_t s_slot_td6_color[TD5_NET_MAX_PLAYERS] = { -1, -1, -1, -1, -1, -1 };
/* [SECONDARY PAINT NET 2026-09-12] Per-slot TD6 secondary colour + pattern,
 * announced alongside the primary colour (see s_slot_td6_color). */
static int32_t s_slot_td6_color2[TD5_NET_MAX_PLAYERS] = { -1, -1, -1, -1, -1, -1 };
static int32_t s_slot_td6_pattern[TD5_NET_MAX_PLAYERS] = { 0 };
static WSAEVENT     s_ws2_event = WSA_INVALID_EVENT;
static int          s_ws2_started;
static int          s_ws2_socket_bound;
static int          s_receive_event_is_ws2;
static SOCKADDR_IN  s_ws2_host_addr;
static SOCKADDR_IN  s_ws2_peer_addrs[TD5_NET_MAX_PLAYERS];
static int          s_ws2_peer_valid[TD5_NET_MAX_PLAYERS];
static SOCKET       s_ws2_disc_socket = INVALID_SOCKET;
/* [S31] Dedicated BROWSE socket (ephemeral port). Queries are sent and the
 * ANNOUNCE replies received here, NOT on the shared 37051 discovery socket:
 * with two instances on one machine both bound to 37051 (SO_REUSEADDR), the
 * host's unicast reply to a 37051 source was delivered to the FIRST binder
 * (the host itself) and the browser never saw any session. */
static SOCKET       s_ws2_browse_socket = INVALID_SOCKET;
static SOCKADDR_IN  s_ws2_enum_host_addrs[MAX_ENUM_SESSIONS];

/* ========================================================================
 * Forward Declarations
 * ======================================================================== */

static DWORD WINAPI     worker_thread_proc(LPVOID param);
static void             handle_app_message(uint32_t sender_id, const void *data, int size);
static void             ring_push(uint32_t type, const void *payload, int size);
static int              ring_pop(uint32_t *type, void **payload, int *size);
static int              ws2_transport_init(void);
static int              ws2_transport_send(uint32_t target_id, const void *data, int size);
static int              ws2_transport_recv(uint32_t *sender_id, void *buf, int buf_size);
static int              ws2_transport_host(const char *name, int max_players);
static int              ws2_transport_join(int session_index);
static int              ws2_transport_join_direct(const char *host_ip, int game_port);
static int              ws2_transport_enum(void);
static void             ws2_transport_shutdown(void);
static int              ws2_bind_socket(u_short port);
static uint32_t         ws2_resolve_sender_id(const SOCKADDR_IN *addr);
static const SOCKADDR_IN *ws2_get_target_addr(uint32_t target_id);
static int              ws2_discovery_init(void);
static void             ws2_discovery_shutdown(void);
static void             ws2_handle_join_request(const SOCKADDR_IN *from_addr,
                                                uint32_t peer_proto_version,
                                                uint32_t peer_knob_hash);
static void             ws2_accept_join(const SOCKADDR_IN *from_addr, const char *name,
                                        const char *password, SOCKET reply_socket,
                                        uint32_t peer_proto_version, uint32_t peer_knob_hash,
                                        uint64_t peer_mods_hash);
static void             ws2_handle_game_control(const void *buf, int size,
                                                const SOCKADDR_IN *from_addr);
static int              ws2_send_join_request(const char *player_name);
static void             ws2_send_join_nak(const SOCKADDR_IN *from_addr, int reason);
static void             ws2_broadcast_roster_info(void);
static void             ws2_send_pings(void);
static void             net_build_status_text(void);
static void             net_begin_client_join(const char *player_name);

/* Per-type handlers (13 DXPTYPE handlers) */
static void handle_frame(uint32_t sender, const void *data, int size);
static void handle_data(uint32_t sender, const void *data, int size);
static void handle_chat(uint32_t sender, const void *data, int size);
static void handle_data_targeted(uint32_t sender, const void *data, int size);
static void handle_start(uint32_t sender, const void *data, int size);
static void handle_ack_request(uint32_t sender, const void *data, int size);
static void handle_ack_reply(uint32_t sender, const void *data, int size);
static void handle_start_confirm(uint32_t sender, const void *data, int size);
static void handle_roster(uint32_t sender, const void *data, int size);
static void handle_disconnect(uint32_t sender, const void *data, int size);
static void handle_resync_req(uint32_t sender, const void *data, int size);
static void handle_resync(uint32_t sender, const void *data, int size);
static void handle_resync_ack(uint32_t sender, const void *data, int size);
static void handle_heartbeat(uint32_t sender, const void *data, int size);
static void handle_hist(uint32_t sender, const void *data, int size);       /* [round G GB] */
static void handle_hist_req(uint32_t sender, const void *data, int size);   /* [round G GB] */

/* Internal helpers */
static void             send_frame_to_all(const TD5_NetFrame *frame);
static void             send_to_all(uint32_t type, const void *data, int size);
static void             refresh_roster(void);
static int              count_active_remote_players(void);
static int              find_slot_by_id(uint32_t player_id);
static void             broadcast_roster(void);
static int              run_resync_barrier_host(void);
static int              run_resync_barrier_client(void);

/* ========================================================================
 * Dispatch table: 13 DXPTYPE handlers indexed by message type
 * ======================================================================== */

typedef void (*MsgHandler)(uint32_t sender, const void *data, int size);

static const MsgHandler s_handlers[16] = {
    /* 0  DXPFRAME          */ handle_frame,
    /* 1  DXPDATA           */ handle_data,
    /* 2  DXPCHAT           */ handle_chat,
    /* 3  DXPDATA_TARGETED  */ handle_data_targeted,
    /* 4  DXPSTART          */ handle_start,
    /* 5  DXPACK_REQUEST    */ handle_ack_request,
    /* 6  DXPACK_REPLY      */ handle_ack_reply,
    /* 7  DXPSTART_CONFIRM  */ handle_start_confirm,
    /* 8  DXPROSTER         */ handle_roster,
    /* 9  DXPDISCONNECT     */ handle_disconnect,
    /* 10 DXPRESYNCREQ      */ handle_resync_req,
    /* 11 DXPRESYNC         */ handle_resync,
    /* 12 DXPRESYNCACK      */ handle_resync_ack,
    /* 13 DXPHEARTBEAT      */ handle_heartbeat,   /* [round F FA, proto v3] */
    /* 14 DXPHIST           */ handle_hist,        /* [round G GB, proto v8] */
    /* 15 DXPHISTREQ        */ handle_hist_req,    /* [round G GB, proto v8] */
};
#define NET_MSG_TYPE_MAX 15   /* highest DXPTYPE this build dispatches */

/* ========================================================================
 * SECTION: LOCKSTEP RELIABILITY (round F FA, proto v3, TD5RE-only)
 *
 * The lockstep stays star-shaped with ONE round in flight: a client sends its
 * input for round R, the host merges every slot's input for R and broadcasts
 * the merged frame R, and only then can anyone sample input for R+1. So the
 * repair is retransmission, not redundancy (there is no "last K inputs" to
 * repeat: input R+1 does not exist before broadcast R arrives).
 *
 *  - Round numbers both ways (TD5_NetFrame.sync_sequence). The host takes a
 *    client input only for the round it is collecting; an input for an OLDER
 *    round means that client missed that broadcast, so the host re-sends it
 *    from s_ls_hist. A client takes only the broadcast it expects.
 *  - The client re-sends its open input every TD5RE_NET_RESEND_MS until the
 *    broadcast arrives: one timer repairs a lost input AND a lost broadcast.
 *  - The worker thread sends a DXPHEARTBEAT every LS_HB_MS while lockstep is
 *    active, so liveness does not depend on the game thread (a peer loading
 *    its level is alive). Silence for TD5RE_NET_DROP_MS = gone: the host drops
 *    that client as a lockstep event (bits 0 from the round it decides, the
 *    slot rides in dropped_mask), a client loses its host.
 *  - DXPSTART / ACK_REPLY / START_CONFIRM are retransmitted and de-duplicated
 *    per slot (a duplicated ACK used to count twice; a duplicated CONFIRM
 *    reset a running client's round to 0).
 *  - The roster stays frozen while lockstep runs; a client that leaves or is
 *    dropped is removed from it once the race is over (td5_net_tick).
 * TD5RE_NET_RELIABLE=0 restores the v2 behaviour (A/B; still proto v3).
 * ======================================================================== */
#define LS_HIST           64      /* merged frames kept for re-sends           */
#define LS_HB_MS          250     /* heartbeat period (worker thread)          */
#define LS_START_RESEND_MS 250    /* DXPSTART / ACK_REPLY re-send period       */
#define LS_START_RESENDS  120     /* ~30 s of handshake re-sends, then give up */

static CRITICAL_SECTION s_ls_cs;
static int              s_ls_cs_init;
static volatile LONG    s_ls_dropped;            /* host: slots dropped this race (in every broadcast) */
static volatile LONG    s_ls_drop_req;           /* host: slots to drop at the next merge */
static volatile LONG    s_ls_leave_deferred;     /* host: slots that left mid-race (roster cleanup after) */
static uint32_t         s_ls_applied_dropped;    /* game thread: dropped mask of the last completed round */
static volatile LONG    s_ls_heard_ms[TD5_NET_MAX_PLAYERS]; /* host: last datagram per slot */
static volatile LONG    s_ls_host_wait_mask;     /* client: host's wait mask (last heartbeat) */
static uint32_t         s_ls_round_start_ms;     /* game thread: when the open round began */
static TD5_NetFrame     s_ls_client_frame;       /* client: open round's input, for re-sends */
static uint32_t         s_ls_client_last_send_ms;
static uint32_t         s_ls_hb_last_ms;         /* worker */
static uint8_t          s_ls_start_pkt[NET_MAX_DATAGRAM];
static int              s_ls_start_len;
static volatile LONG    s_ls_start_unacked;      /* host: slots that have not ACKed DXPSTART */
static uint32_t         s_ls_start_last_ms;      /* worker */
static int              s_ls_start_resends;      /* worker */
static volatile LONG    s_ls_cl_start_acked;     /* client: ACKed a DXPSTART, waiting for CONFIRM */
static uint32_t         s_ls_cl_ack_last_ms;     /* worker */
static int              s_ls_cl_ack_resends;     /* worker */
static uint32_t         s_sim_knob_hash;         /* net_sim_knob_hash() at init */
static char             s_join_nak_detail[64];   /* client: host's mod list on a MODS refusal */
static int              s_sim_knob_count;

typedef struct LsStats {
    uint32_t rounds;          /* rounds completed                               */
    uint32_t resends;         /* client: input re-sends                         */
    uint32_t dup_in;          /* duplicate / old frames received and ignored    */
    uint32_t stale_replies;   /* host: broadcasts re-sent for a stale input     */
    uint32_t future_drops;    /* frames for a round not open yet (ignored)      */
    uint32_t start_resends;   /* DXPSTART / ACK_REPLY / CONFIRM re-sends        */
    uint32_t max_wait_ms;     /* longest round (input sampled -> merged frame), round 0 excluded */
    uint32_t first_round_ms;  /* round 0: mostly the slowest peer's level load  */
    uint32_t waits_over_100;  /* rounds that took > 100 ms                      */
    uint64_t sum_wait_ms;
} LsStats;
static LsStats s_ls_stats;
static int     s_ls_stats_logged;
/* [round F FA] pause-menu race actions in the lockstep (TD5_NET_ACTION_*) */
static volatile LONG s_ls_action_req;          /* this machine's pending request        */
static volatile LONG s_ls_slot_action[TD5_NET_MAX_PLAYERS]; /* host: requests of the round */
static int           s_ls_round_action;        /* game thread: action of the round just done */
static uint32_t      s_ls_round_action_arg;
/* Client re-send timer: smoothed round trip (send -> merged frame) and its
 * mean deviation, sampled only on rounds that needed no re-send (Karn), so the
 * re-send interval follows the link: TD5RE_NET_RESEND_MS on a LAN, longer on a
 * jittery link instead of re-sending every 50 ms into a 200 ms round trip. */
static int     s_ls_srtt_ms;
static int     s_ls_rttvar_ms;
static int     s_ls_round_resent;

/* ---- [round G GB] round store, input delay, rejoin (proto v8) ------------
 * ROUND STORE: every merged round of the race, by round number (host: written
 * at the merge; client: written by the worker from broadcasts and, for a
 * rejoining player, from DXPHIST history). A client consumes rounds from here
 * in order on the game thread, so several rounds may be in flight (input delay)
 * and a rejoiner can replay the whole race from round 0. Chunks are allocated on
 * first use and kept; ls_begin_lockstep clears them. A slot is valid when its
 * tag is round + 1 (written last, after a barrier). */
typedef struct LsRound {
    uint32_t bits[TD5_NET_MAX_PLAYERS];
    float    dt;
    uint32_t dropped;
    uint32_t action;
    uint32_t action_arg;
    uint32_t rejoin_mask;
} LsRound;                                    /* 44 bytes; also the DXPHIST record */
typedef struct LsStoreEnt { LsRound r; volatile LONG tag; } LsStoreEnt;
#define LS_STORE_CHUNK   4096
#define LS_STORE_CHUNKS  64
#define LS_STORE_CAP     ((uint32_t)LS_STORE_CHUNK * LS_STORE_CHUNKS)   /* 262144 rounds = 2.4 h */
static LsStoreEnt *volatile s_ls_store[LS_STORE_CHUNKS];
/* INPUT RING: inputs by the round they are FOR. Host: every slot's (its own
 * included); client: its own row only. Rounds below the input delay carry no
 * input (0) on every peer. */
#define LS_IN_RING 32
typedef struct LsIn { volatile LONG tag; uint32_t bits; } LsIn;
static LsIn     s_ls_in[TD5_NET_MAX_PLAYERS][LS_IN_RING];
static int      s_ls_delay;                   /* this race's input delay (rounds) */
static uint32_t s_ls_cl_in_floor;             /* client: first round it submits input for */
/* Rejoin, host side (per slot) */
#define RJ_NONE      0
#define RJ_STARTING  1   /* JOIN_ACK + DXPSTART sent, waiting for its ACK      */
#define RJ_SYNCING   2   /* replaying: served history + every live broadcast   */
#define RJ_SCHEDULED 3   /* takeover round chosen, waiting for it              */
static volatile LONG s_ls_rj_state[TD5_NET_MAX_PLAYERS];
static volatile LONG s_ls_rj_ready[TD5_NET_MAX_PLAYERS];
static volatile LONG s_ls_rj_takeover[TD5_NET_MAX_PLAYERS];
static uint32_t      s_ls_rj_start_ms[TD5_NET_MAX_PLAYERS];   /* worker: DXPSTART re-send clock */
static uint32_t      s_ls_rj_accept_ms[TD5_NET_MAX_PLAYERS];  /* when the rejoin was accepted (measurements) */
static uint32_t      s_ls_rj_accept_round[TD5_NET_MAX_PLAYERS];
static int           s_ls_rj_start_resends[TD5_NET_MAX_PLAYERS];
static volatile LONG s_ls_race_ending;        /* host: the race-end trigger fired (game thread) */
static volatile LONG s_ls_finished_mask;      /* host: slots whose car finished (game thread) */
static volatile LONG s_rj_refusal;            /* client: last rejoin refusal (shown once) */
/* Rejoin, client side */
static volatile LONG s_cl_rj;                 /* joined a running race: replay before input */
static volatile LONG s_cl_rj_latest;          /* rounds the host has merged (last report) */
static volatile LONG s_cl_rj_takeover;        /* takeover round, -1 = not scheduled yet */
static volatile LONG s_cl_rj_over;            /* the host's race ended during the replay */
static volatile LONG s_ls_rj_over_mask;       /* host: slots whose replay the race end cut short */
#define LS_HIST_RACE_OVER 0xFFFFFFFEu         /* DXPHIST takeover word: the race is over */
static uint32_t      s_cl_rj_req_ms;          /* game thread: last DXPHISTREQ */
static uint32_t      s_cl_rj_req_from;
static uint32_t      s_cl_rj_contig;          /* game thread: first round not in the store */
static uint32_t      s_cl_rj_started;         /* round count when the catch-up began (progress) */
static uint32_t      s_cl_rj_t0;              /* game thread: first replayed round (ms) */
static int           s_cl_rj_ready_logged;
static uint32_t      s_ls_applied_rejoin;     /* rejoin_mask of the last completed round */
#define LS_HIST_PER_DGRAM 20                  /* 24 + 20 * 44 = 904 bytes */
#define LS_HIST_BURST     8                   /* datagrams per DXPHISTREQ */
static void ls_store_clear(void);
static int  ls_net_rejoin_on(void);

static uint32_t ls_now(void)
{
    uint32_t t = td5_plat_time_ms();
    return t ? t : 1u;   /* 0 stays reserved for "never" */
}

/* ms from `then` to `now`, never negative. The stamps are written by the
 * worker thread while the game thread holds an older `now`; an unsigned
 * now - then then wrapped to ~4294967295 ms and read as "silent for 49 days"
 * (a 5% loss loopback run dropped its client that way). */
static uint32_t ls_since(uint32_t now, uint32_t then)
{
    int32_t d = (int32_t)(now - then);
    return d < 0 ? 0u : (uint32_t)d;
}

/* Knobs (read once; the first read happens in td5_net_init on the game thread). */
static int net_ls_reliable(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_flag_on("TD5RE_NET_RELIABLE");   /* default ON */
    return v;
}
static int net_ls_resend_ms(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_NET_RESEND_MS", 25, 10, 1000);
    return v;
}
static int net_ls_drop_ms(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_NET_DROP_MS", 10000, 2000, 120000);
    return v;
}
/* [round F FA item 4] who may pause a net race: everyone (0, default) or only
 * the host (1). Read on the host only; the merged frame carries the result. */
static int net_pause_host_only(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_NET_PAUSE_HOST_ONLY", 0, 0, 1);
    return v;
}

int td5_net_drop_ms(void) { return net_ls_drop_ms(); }

int td5_net_wait_show_ms(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_NET_WAIT_SHOW_MS", 1000, 0, 60000);
    return v;
}

static void ls_lock(void)   { if (s_ls_cs_init) EnterCriticalSection(&s_ls_cs); }
static void ls_unlock(void) { if (s_ls_cs_init) LeaveCriticalSection(&s_ls_cs); }

/* Fresh lockstep: called right BEFORE s_active goes 1 (host: last ACK in;
 * client: START_CONFIRM). The game thread is in the lobby then, so resetting
 * its round state (s_nb_*) from the worker is safe. */
static void ls_begin_lockstep(void)
{
    int i;
    uint32_t now = ls_now();
    ls_lock();
    InterlockedExchange(&s_ls_dropped, 0);
    InterlockedExchange(&s_ls_drop_req, 0);
    InterlockedExchange(&s_ls_host_wait_mask, 0);
    s_ls_applied_dropped = 0;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        InterlockedExchange(&s_ls_heard_ms[i], (LONG)now);
        s_player_sync_received[i] = 0;
    }
    s_nb_host_started = 0;
    s_nb_client_sent  = 0;
    s_ls_round_start_ms = 0;
    s_ls_client_last_send_ms = 0;
    s_ls_srtt_ms = 0;
    s_ls_rttvar_ms = 0;
    s_ls_round_resent = 0;
    InterlockedExchange(&s_ls_action_req, 0);
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) InterlockedExchange(&s_ls_slot_action[i], 0);
    s_ls_round_action = 0;
    s_ls_round_action_arg = 0;
    memset(&s_ls_stats, 0, sizeof(s_ls_stats));
    s_ls_stats_logged = 0;
    /* [round G GB] fresh round store + input ring; this race's input delay comes
     * from the race config (host: composed at START; client: the DXPSTART copy) */
    ls_store_clear();
    memset(s_ls_in, 0, sizeof(s_ls_in));
    s_ls_delay = s_race_config_valid ? (int)s_race_config.input_delay : 0;
    if (s_ls_delay < 0) s_ls_delay = 0;
    if (s_ls_delay > (int)TD5_NETFRAME_IN_MAX - 1) s_ls_delay = (int)TD5_NETFRAME_IN_MAX - 1;
    s_ls_cl_in_floor = (uint32_t)s_ls_delay;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        InterlockedExchange(&s_ls_rj_state[i], RJ_NONE);
        InterlockedExchange(&s_ls_rj_ready[i], 0);
        InterlockedExchange(&s_ls_rj_takeover[i], 0);
    }
    InterlockedExchange(&s_ls_race_ending, 0);
    InterlockedExchange(&s_ls_finished_mask, 0);
    InterlockedExchange(&s_cl_rj_latest, 0);
    InterlockedExchange(&s_cl_rj_takeover, -1);
    InterlockedExchange(&s_cl_rj_over, 0);
    InterlockedExchange(&s_ls_rj_over_mask, 0);
    s_cl_rj_req_ms = 0;
    s_cl_rj_req_from = 0;
    s_cl_rj_contig = 0;
    s_cl_rj_started = 0;
    s_cl_rj_t0 = 0;
    s_cl_rj_ready_logged = 0;
    s_ls_applied_rejoin = 0;
    TD5_LOG_I(NET_LOG, "lockstep: begin (%s), input delay %d round(s)%s",
              s_is_host ? "host" : "client", s_ls_delay,
              (!s_is_host && s_cl_rj) ? ", REJOINING a running race" : "");
    /* The generation-counted resync barrier exists for topology changes in a
     * running lockstep. Lobby joins armed it, so it fired on the first race
     * round: clients reset their round to 0 and re-sent round 0 (and one that
     * had already taken broadcast 0 could take it twice). The START handshake
     * above is the barrier now; the roster cannot change during a race. */
    if (net_ls_reliable())
        InterlockedExchange(&s_sync_generation, 0);
    ls_unlock();
}

static int ls_client_rto_ms(void)
{
    int rto = s_ls_srtt_ms ? s_ls_srtt_ms + 4 * s_ls_rttvar_ms : 0;
    if (rto < net_ls_resend_ms()) rto = net_ls_resend_ms();
    if (rto > 500) rto = 500;
    return rto;
}

void td5_net_log_stats(const char *why)
{
    double mean;
    if (s_ls_stats_logged || s_ls_stats.rounds == 0) return;
    s_ls_stats_logged = 1;
    mean = s_ls_stats.rounds > 1
               ? (double)s_ls_stats.sum_wait_ms / (double)(s_ls_stats.rounds - 1) : 0.0;
    TD5_LOG_I(NET_LOG, "[NETSTAT] %s role=%s reliable=%d rounds=%u resends=%u dup_in=%u "
              "stale_replies=%u future=%u start_resends=%u wait_max=%ums wait_mean=%.1fms "
              "waits_over_100ms=%u first_round=%ums rto=%dms dropped=0x%X",
              why ? why : "-", s_is_host ? "host" : "client", net_ls_reliable(),
              s_ls_stats.rounds, s_ls_stats.resends, s_ls_stats.dup_in,
              s_ls_stats.stale_replies, s_ls_stats.future_drops, s_ls_stats.start_resends,
              s_ls_stats.max_wait_ms, mean, s_ls_stats.waits_over_100,
              s_ls_stats.first_round_ms, ls_client_rto_ms(), (unsigned)s_ls_applied_dropped);
}

/* One completed round: per-round wait for the stats (game thread). */
static void ls_round_done(void)
{
    uint32_t w = s_ls_round_start_ms ? ls_since(ls_now(), s_ls_round_start_ms) : 0;
    if (s_ls_stats.rounds == 0) {
        s_ls_stats.first_round_ms = w;
        s_ls_stats.rounds++;
        s_ls_round_start_ms = 0;
        return;
    }
    s_ls_stats.rounds++;
    s_ls_stats.sum_wait_ms += w;
    if (w > s_ls_stats.max_wait_ms) s_ls_stats.max_wait_ms = w;
    if (w > 100) s_ls_stats.waits_over_100++;
    s_ls_round_start_ms = 0;
}

/* [round G GB] Input ring (see the round-store note above). */
static void ls_in_put(int slot, uint32_t r, uint32_t bits)
{
    LsIn *e = &s_ls_in[slot][r % LS_IN_RING];
    e->bits = bits;
    MemoryBarrier();
    InterlockedExchange(&e->tag, (LONG)(r + 1u));
}
static int ls_in_get(int slot, uint32_t r, uint32_t *bits)
{
    const LsIn *e;
    if (r < (uint32_t)s_ls_delay) { *bits = 0; return 1; }   /* before the first delayed input */
    e = &s_ls_in[slot][r % LS_IN_RING];
    if ((uint32_t)e->tag != r + 1u) return 0;
    MemoryBarrier();
    *bits = e->bits;
    return 1;
}

/* Host: the remote slots the open round still lacks input from. */
static uint32_t ls_host_wait_mask(void)
{
    uint32_t m = 0, dropped = (uint32_t)s_ls_dropped, b;
    uint32_t r = s_sync_sequence;
    int i;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        if (i == s_local_slot || !s_roster[i].active) continue;
        if (dropped & (1u << i)) continue;
        if (!ls_in_get(i, r, &b)) m |= 1u << i;
    }
    return m;
}

/* Host, game thread, while a round waits: turn drop requests (a client left
 * mid-race) and silent clients into lockstep drops. A dropped slot merges as
 * 0 from this round on, on every peer (the mask rides in the broadcast). */
static void ls_host_apply_drops(void)
{
    uint32_t req = (uint32_t)InterlockedExchange(&s_ls_drop_req, 0);
    uint32_t now = ls_now();
    uint32_t dropped = (uint32_t)s_ls_dropped;
    int drop_ms = net_ls_drop_ms();
    int i;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        uint32_t bit = 1u << i;
        if (i == s_local_slot || !s_roster[i].active || (dropped & bit)) continue;
        if (ls_since(now, (uint32_t)s_ls_heard_ms[i]) > (uint32_t)drop_ms) req |= bit;
    }
#ifndef TD5RE_RELEASE
    {   /* [round G GB] DEV: TD5RE_NET_TEST_DROP="slot:round" drops that slot at that
         * round exactly (repeatable drop rows; the dropped peer is told and leaves) */
        static int parsed = 0, nd = 0, ts[4];
        static unsigned tr[4];
        int k;
        if (!parsed) {   /* "slot:round[,slot:round...]" (up to 4) */
            const char *e = getenv("TD5RE_NET_TEST_DROP");
            parsed = 1;
            while (e && *e && nd < 4 && sscanf(e, "%d:%u", &ts[nd], &tr[nd]) == 2) {
                nd++;
                e = strchr(e, ',');
                if (e) e++;
            }
        }
        for (k = 0; k < nd; k++)
            if (ts[k] > 0 && ts[k] < TD5_NET_MAX_PLAYERS && s_sync_sequence == tr[k] &&
                !(dropped & (1u << ts[k])))
                req |= 1u << ts[k];
    }
#endif
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        uint32_t bit = 1u << i;
        uint32_t msg = TD5_DXPDISCONNECT;
        if (!(req & bit) || (dropped & bit) || i == s_local_slot || !s_roster[i].active) continue;
        TD5_LOG_W(NET_LOG, "lockstep: dropping slot %d (%s) at round %u: %s", i,
                  s_roster[i].name[0] ? s_roster[i].name : "?", (unsigned)s_sync_sequence,
                  (ls_since(now, (uint32_t)s_ls_heard_ms[i]) > (uint32_t)drop_ms) ? "silent" : "left");
        /* Tell it (it may still be alive behind a long outage) before it stops
         * getting anything from us. */
        if (s_transport_send) s_transport_send(s_roster[i].id, &msg, 4);
        InterlockedOr(&s_ls_dropped, (LONG)bit);
        InterlockedOr(&s_ls_leave_deferred, (LONG)bit);
    }
}

/* Worker thread, every wake (<= 100 ms): heartbeats + handshake re-sends. */
static void ls_worker_service(void)
{
    uint32_t now;
    if (!net_ls_reliable() || !s_transport_send || s_ws2_socket == INVALID_SOCKET)
        return;
    now = ls_now();

    /* Host: re-send DXPSTART to the clients that have not ACKed it. */
    if (s_is_host && !s_active && s_ls_start_unacked && s_ls_start_len > 0 &&
        ls_since(now, s_ls_start_last_ms) >= LS_START_RESEND_MS && s_ls_start_resends < LS_START_RESENDS) {
        uint32_t m = (uint32_t)s_ls_start_unacked;
        int i;
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
            if ((m & (1u << i)) && s_roster[i].active)
                s_transport_send(s_roster[i].id, s_ls_start_pkt, s_ls_start_len);
        s_ls_start_last_ms = now;
        s_ls_start_resends++;
        s_ls_stats.start_resends++;
    }
    /* Client: re-send ACK_REPLY until START_CONFIRM arrives. */
    if (!s_is_host && s_is_client && !s_active && s_ls_cl_start_acked &&
        ls_since(now, s_ls_cl_ack_last_ms) >= LS_START_RESEND_MS && s_ls_cl_ack_resends < LS_START_RESENDS) {
        uint32_t one = TD5_DXPACK_REPLY;
        s_transport_send(0, &one, 4);
        s_ls_cl_ack_last_ms = now;
        s_ls_cl_ack_resends++;
        s_ls_stats.start_resends++;
    }
    /* [round G GB item 1] Host: re-send the race's DXPSTART to a rejoiner until it ACKs. */
    if (s_is_host && s_active && s_ls_start_len > 0) {
        int i;
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            if (s_ls_rj_state[i] != RJ_STARTING || !s_ws2_peer_valid[i]) continue;
            if (ls_since(now, s_ls_rj_start_ms[i]) < LS_START_RESEND_MS) continue;
            if (s_ls_rj_start_resends[i]++ >= LS_START_RESENDS) {
                InterlockedExchange(&s_ls_rj_state[i], RJ_NONE);
                TD5_LOG_W(NET_LOG, "lockstep: rejoin of slot %d gave up: no ACK to the race start", i);
                continue;
            }
            s_transport_send(s_roster[i].id, s_ls_start_pkt, s_ls_start_len);
            s_ls_rj_start_ms[i] = now;
        }
    }
    /* Heartbeat while lockstep runs. */
    if (s_active && ls_since(now, s_ls_hb_last_ms) >= LS_HB_MS) {
        uint32_t hb[4];
        hb[0] = TD5_DXPHEARTBEAT;
        hb[1] = s_sync_sequence;
        hb[2] = s_is_host ? ls_host_wait_mask() : 0u;
        hb[3] = 0;
        s_transport_send(0, hb, (int)sizeof(hb));   /* host: every live client; client: the host */
        s_ls_hb_last_ms = now;
    }
}

/* ---- Sim-knob handshake ---------------------------------------------------
 * Env-only knobs that change the simulation (TD5RE_ACTOR_ORDER_FAITHFUL and
 * friends) must match on every peer or the lockstep desyncs with no error.
 * Hash every TD5RE_* variable except the ones that only touch this machine
 * (presentation, logs, test harness, net transport timing). Sorted, so the
 * environment's order does not matter. */
static int net_knob_is_local_only(const char *e)
{
    static const char *const k_local[] = {
        "TD5RE_WINDOW_TITLE", "TD5RE_CONTROL_PORT", "TD5RE_TICK_HASH", "TD5RE_FRAMEDUMP",
        "TD5RE_FRAME_CAP", "TD5RE_RT=", "TD5RE_RT_", "TD5RE_D3D12_", "TD5RE_FREECAM_",
        "TD5RE_CAM_", "TD5RE_MINIMAP_", "TD5RE_LOBBY_", "TD5RE_MP_DEVICE_DEDUP",
        "TD5RE_LAN_JOIN_WAIT", "TD5RE_NET_LOBBY", "TD5RE_NET_AUTOSTART", "TD5RE_NET_SELFTEST",
        "TD5RE_NET_RESEND_MS", "TD5RE_NET_DROP_MS", "TD5RE_NET_TEST_",   /* [round G GB] every dev test knob */
        "TD5RE_NET_WAIT_SHOW_MS", "TD5RE_RAND_AUDIT", "TD5RE_TG_REPORTS", "TD5RE_R14_GENPROF",
        "TD5RE_CLI_PERSIST", "TD5RE_HITCH", "TD5RE_PROFILE", "TD5RE_ALLOC_LOG", "TD5RE_LOG",
        "TD5RE_TRACE_CAP_QUIT_ON_FINISH", "TD5RE_SELFTEST_",
        "TD5RE_MODS",   /* + TD5RE_MODS_DIR: a local path; the mods hash covers the content */
        "TD5RE_NET_FORCE_",   /* host-only dev overrides of the replicated race config */
        "TD5RE_NET_BIND_ADDR", "TD5RE_NET_PAUSE_HOST_ONLY",
        "TD5RE_NET_INPUT_DELAY", "TD5RE_NET_REJOIN",   /* [round G GB] host-side choices, replicated */
        "TD5RE_NET_MOD_",                              /* [round G GB item 4] download limits, per player */
    };
    size_t i;
    for (i = 0; i < sizeof(k_local) / sizeof(k_local[0]); i++)
        if (strncmp(e, k_local[i], strlen(k_local[i])) == 0) return 1;
    return 0;
}
static int net_knob_cmp(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}
/* The hash covers the environment AS LAUNCHED: the game itself writes TD5RE_*
 * variables later from menu / INI choices (render scale, geo place, the auto
 * track sliders, RT tiers), and those are either replicated in the race config
 * or not sim state, so they must not refuse a join. A constructor runs after
 * the CRT built _environ and before main(), i.e. before any _putenv. */
static uint32_t s_knob_boot_hash;
static int      s_knob_boot_count;
static char     s_knob_boot_names[512];
static int      s_knob_boot_done;
static void net_sim_knob_snapshot(void)
{
    const char *list[256];
    int n = 0, i;
    size_t nl = 0;
    uint32_t h = 2166136261u;
    char **e;
    for (e = _environ; e && *e && n < 256; e++)
        if (strncmp(*e, "TD5RE_", 6) == 0 && !net_knob_is_local_only(*e))
            list[n++] = *e;
    qsort(list, (size_t)n, sizeof(list[0]), net_knob_cmp);
    s_knob_boot_names[0] = '\0';
    for (i = 0; i < n; i++) {
        const unsigned char *p = (const unsigned char *)list[i];
        const char *eq = strchr(list[i], '=');
        size_t len = eq ? (size_t)(eq - list[i]) : strlen(list[i]);
        while (*p) { h ^= *p++; h *= 16777619u; }
        h ^= 0xFFu; h *= 16777619u;   /* separator */
        if (nl + len + 2 < sizeof(s_knob_boot_names)) {
            if (nl) s_knob_boot_names[nl++] = ',';
            memcpy(s_knob_boot_names + nl, list[i], len);
            nl += len;
            s_knob_boot_names[nl] = '\0';
        }
    }
    s_knob_boot_hash  = h;
    s_knob_boot_count = n;
    s_knob_boot_done  = 1;
}
__attribute__((constructor)) static void net_sim_knob_boot(void)
{
    net_sim_knob_snapshot();
}
static uint32_t net_sim_knob_hash(int *count_out)
{
    if (!s_knob_boot_done) net_sim_knob_snapshot();   /* no constructor: best effort */
    TD5_LOG_I(NET_LOG, "sim knob hash 0x%08X over %d TD5RE_ knob(s) set at launch: %s",
              (unsigned)s_knob_boot_hash, s_knob_boot_count,
              s_knob_boot_count ? s_knob_boot_names : "(none)");
    if (count_out) *count_out = s_knob_boot_count;
    return s_knob_boot_hash;
}

int td5_net_request_race_action(int code)
{
    if (code == TD5_NET_ACTION_RESTART && !s_is_host) return 0;
    if (code < TD5_NET_ACTION_RESTART || code > TD5_NET_ACTION_ENDRACE) return 0;
    InterlockedExchange(&s_ls_action_req, (LONG)code);
    TD5_LOG_I(NET_LOG, "lockstep: race action %d requested at round %u", code,
              (unsigned)s_sync_sequence);
    return 1;
}

int td5_net_take_round_action(uint32_t *arg)
{
    int a = s_ls_round_action;
    if (arg) *arg = s_ls_round_action_arg;
    s_ls_round_action = 0;
    s_ls_round_action_arg = 0;
    return a;
}

int td5_net_race_action_pending(void)
{
    return s_ls_action_req != 0;
}

uint32_t td5_net_current_round(void)
{
    return s_sync_sequence;
}

uint32_t td5_net_dropped_mask(void)
{
    return s_ls_applied_dropped;
}

uint32_t td5_net_stall_info(uint32_t *who)
{
    uint32_t m = 0;
    if (who) *who = 0;
    if (!s_active || !s_ls_round_start_ms) return 0;
    if (s_is_host) {
        if (!s_nb_host_started) return 0;
        m = ls_host_wait_mask();
    } else {
        if (!s_nb_client_sent) return 0;
        m = (uint32_t)s_ls_host_wait_mask & ~(1u << (s_local_slot & 31));
        if (!m) m = 1u;   /* waiting on the host itself (slot 0) */
    }
    if (who) *who = m;
    return ls_since(ls_now(), s_ls_round_start_ms);
}

/* ---- [round G GB] round store ------------------------------------------- */
static LsStoreEnt *ls_store_ent(uint32_t r, int alloc)
{
    uint32_t idx = r % LS_STORE_CAP;
    uint32_t c = idx / LS_STORE_CHUNK;
    LsStoreEnt *chunk = s_ls_store[c];
    if (!chunk) {
        LsStoreEnt *fresh;
        if (!alloc) return NULL;
        fresh = (LsStoreEnt *)calloc(LS_STORE_CHUNK, sizeof(LsStoreEnt));
        if (!fresh) return NULL;
        if (InterlockedCompareExchangePointer((PVOID volatile *)&s_ls_store[c], fresh, NULL) != NULL)
            free(fresh);                       /* another thread won the race */
        chunk = s_ls_store[c];
    }
    return &chunk[idx % LS_STORE_CHUNK];
}
static int ls_store_has(uint32_t r)
{
    LsStoreEnt *e = ls_store_ent(r, 0);
    return e && (uint32_t)e->tag == r + 1u;
}
static void ls_store_put(uint32_t r, const LsRound *rec)
{
    LsStoreEnt *e = ls_store_ent(r, 1);
    if (!e) return;
    e->r = *rec;
    MemoryBarrier();
    InterlockedExchange(&e->tag, (LONG)(r + 1u));
}
static int ls_store_get(uint32_t r, LsRound *out)
{
    LsStoreEnt *e = ls_store_ent(r, 0);
    if (!e || (uint32_t)e->tag != r + 1u) return 0;
    MemoryBarrier();
    *out = e->r;
    return 1;
}
static void ls_store_clear(void)
{
    int c;
    for (c = 0; c < LS_STORE_CHUNKS; c++)
        if (s_ls_store[c]) memset((void *)s_ls_store[c], 0, LS_STORE_CHUNK * sizeof(LsStoreEnt));
}
/* The broadcast datagram of stored round r. */
static void ls_frame_from(uint32_t r, const LsRound *rec, TD5_NetFrame *f)
{
    int i;
    memset(f, 0, sizeof(*f));
    f->msg_type = TD5_DXPFRAME;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) f->control_bits[i] = rec->bits[i];
    f->frame_delta_time = rec->dt;
    f->sync_sequence    = r;
    f->dropped_mask     = rec->dropped;
    f->action           = rec->action;
    f->action_arg       = rec->action_arg;
    f->rejoin_mask      = rec->rejoin_mask;
}

/* ---- [round G GB item 1] rejoin a running race -----------------------------
 * A player the host dropped (silent, left, crashed) joins again under the same
 * nickname while the race runs. The host answers with the race's original
 * DXPSTART, the player loads the same race and REPLAYS every merged round from
 * round 0 (DXPHIST history + the live broadcasts) as fast as its machine can
 * simulate, so its state is the others' state by construction: same exe, same
 * race config, same inputs, tick-exact sim. Meanwhile the AI drives its car on
 * every peer. When it is close to live it says READY; the host picks a takeover
 * round T (TD5RE_NET_REJOIN_LEAD rounds ahead) and, when it opens round T,
 * clears the slot from the dropped mask: every peer hands the car back to the
 * player at that round's tick. Proof of sync: the rejoiner's per-tick hash rows
 * (TD5RE_TICK_HASH) equal the host's from tick 0, the replayed ones included. */
static int ls_net_rejoin_on(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_NET_REJOIN", 1, 0, 1);
    return v;
}
static int ls_rejoin_lead(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_NET_REJOIN_LEAD", 90, 2, 900);   /* 3 s: YOUR CAR IN 3, 2, 1 */
    return v;
}
static uint32_t ls_rj_mask(void)
{
    uint32_t m = 0;
    int i;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        if (s_ls_rj_state[i] >= RJ_SYNCING) m |= 1u << i;
    return m;
}

/* Host, game thread, under ls_lock, when it opens a round: schedule the
 * takeover of a rejoiner that said READY, give the car back at the takeover
 * round, give up on a rejoiner that went silent. */
static void ls_rj_round_open(void)
{
    uint32_t now = ls_now(), r = s_sync_sequence;
    int i;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        LONG st = s_ls_rj_state[i];
        uint32_t bit = 1u << i;
        if (st == RJ_NONE || i == s_local_slot) continue;
        if (ls_since(now, (uint32_t)s_ls_heard_ms[i]) > (uint32_t)net_ls_drop_ms() ||
            !((uint32_t)s_ls_dropped & bit)) {
            TD5_LOG_W(NET_LOG, "lockstep: rejoin of slot %d (%s) abandoned at round %u (%s)",
                      i, s_roster[i].name, (unsigned)r,
                      ((uint32_t)s_ls_dropped & bit) ? "silent" : "not dropped");
            InterlockedExchange(&s_ls_rj_state[i], RJ_NONE);
            continue;
        }
        if (st == RJ_SYNCING && s_ls_rj_ready[i]) {
            uint32_t t = r + (uint32_t)ls_rejoin_lead();
#ifndef TD5RE_RELEASE
            {   /* DEV: TD5RE_NET_TEST_REJOIN_ROUND=N pins the takeover round (repeatable rows) */
                static int tr = -2;
                if (tr == -2) tr = td5_env_int("TD5RE_NET_TEST_REJOIN_ROUND", -1, -1, 1 << 30);
                if (tr >= 0) t = ((uint32_t)tr > r + 2u) ? (uint32_t)tr : r + 2u;
            }
#endif
            InterlockedExchange(&s_ls_rj_takeover[i], (LONG)t);
            InterlockedExchange(&s_ls_rj_state[i], RJ_SCHEDULED);
            TD5_LOG_I(NET_LOG, "lockstep: slot %d (%s) is caught up at round %u -> takes its car back at round %u",
                      i, s_roster[i].name, (unsigned)r, (unsigned)t);
        } else if (st == RJ_SCHEDULED && r >= (uint32_t)s_ls_rj_takeover[i]) {
            InterlockedAnd(&s_ls_dropped, ~(LONG)bit);
            InterlockedAnd(&s_ls_leave_deferred, ~(LONG)bit);
            InterlockedExchange(&s_ls_heard_ms[i], (LONG)now);
            InterlockedExchange(&s_ls_rj_state[i], RJ_NONE);
            TD5_LOG_I(NET_LOG, "lockstep: slot %d (%s) REJOINED: drives again from round %u",
                      i, s_roster[i].name, (unsigned)r);
        }
    }
}

/* Host: the rejoin gate (worker thread, at JOIN_REQ while a race runs).
 * Returns the slot to hand back, or -1 with *why set (TD5_NET rejoin refusal). */
static int ls_rejoin_slot_for(const char *name, int *why)
{
    int i, slot = -1;
    *why = 0;
    if (!name || !name[0]) return -1;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        if (i == s_local_slot || !s_roster[i].active) continue;
        if (!((uint32_t)s_ls_dropped & (1u << i))) continue;
        if (_stricmp(s_roster[i].name, name) == 0) { slot = i; break; }
    }
    if (slot < 0) return -1;                                   /* not a dropped player: normal path */
    if (!ls_net_rejoin_on())                       { *why = 4; return -1; }
    if (s_ls_race_ending)                          { *why = 1; return -1; }
    if ((uint32_t)s_ls_finished_mask & (1u << slot)) { *why = 2; return -1; }
    if (s_sync_sequence + LS_STORE_CHUNK >= LS_STORE_CAP) { *why = 3; return -1; }
    return slot;
}

/* Client, game thread: ask the host for the next rounds it lacks, and say
 * READY once it is close to live. */
static void ls_rj_pull(uint32_t now, uint32_t cur)
{
    uint32_t latest = (uint32_t)s_cl_rj_latest;
    uint32_t req[4];
    int due;
    if (s_cl_rj_contig < cur) s_cl_rj_contig = cur;
    while (s_cl_rj_contig < cur + LS_STORE_CHUNK && ls_store_has(s_cl_rj_contig)) s_cl_rj_contig++;
    due = ls_since(now, s_cl_rj_req_ms) >= (uint32_t)((latest && s_cl_rj_contig >= latest) ? 100 : 30) ||
          (s_cl_rj_contig >= s_cl_rj_req_from + (LS_HIST_PER_DGRAM * LS_HIST_BURST) / 2u &&
           s_cl_rj_contig < latest);
    if (!due || !s_transport_send) return;
    req[0] = TD5_DXPHISTREQ;
    req[1] = s_cl_rj_contig;
    req[2] = (latest && cur + 10u >= latest) ? cur : 0xFFFFFFFFu;   /* READY: within 1/3 s of live */
    if (req[2] != 0xFFFFFFFFu && !s_cl_rj_ready_logged) {
        uint32_t el = s_cl_rj_t0 ? ls_since(now, s_cl_rj_t0) : 0;
        s_cl_rj_ready_logged = 1;
        TD5_LOG_I(NET_LOG, "lockstep: rejoin: READY: replayed %u rounds in %u ms (%.0f rounds/s, %.1fx real time)",
                  (unsigned)cur, (unsigned)el, el ? cur * 1000.0 / el : 0.0, el ? cur * 1000.0 / el / 30.0 : 0.0);
    }
    req[3] = 0;
    s_transport_send(0, req, (int)sizeof(req));
    s_cl_rj_req_ms = now;
    s_cl_rj_req_from = s_cl_rj_contig;
}

int td5_net_input_delay(void) { return s_ls_delay; }
uint32_t td5_net_input_round(void) { return s_sync_sequence + (uint32_t)s_ls_delay; }
uint32_t td5_net_rejoin_mask(void) { return s_ls_applied_rejoin; }

int td5_net_rejoin_status(uint32_t *backlog, int *progress_pct, int *takeover_in)
{
    uint32_t cur = s_sync_sequence, latest = (uint32_t)s_cl_rj_latest;
    LONG t = s_cl_rj_takeover;
    if (backlog) *backlog = 0;
    if (progress_pct) *progress_pct = 0;
    if (takeover_in) *takeover_in = -1;
    if (s_is_host || !s_active || !s_cl_rj) return 0;
    if (backlog) {
        uint32_t c = cur;
        while (c < cur + 64u && ls_store_has(c)) c++;
        *backlog = c - cur;
    }
    if (progress_pct && latest) *progress_pct = (int)((uint64_t)cur * 100u / latest);
    if (progress_pct && *progress_pct > 100) *progress_pct = 100;
    if (takeover_in && t >= 0) *takeover_in = (int)((uint32_t)t - cur);
    return 1;
}

void td5_net_set_race_flags(int ending, uint32_t finished_mask)
{
    InterlockedExchange(&s_ls_race_ending, ending ? 1 : 0);
    InterlockedExchange(&s_ls_finished_mask, (LONG)finished_mask);
}

int td5_net_take_rejoin_refusal(void)
{
    return (int)InterlockedExchange(&s_rj_refusal, 0);
}

/* ========================================================================
 * Ring Buffer Implementation
 *
 * 16-entry ring, lock-free single-producer (worker) / single-consumer (game).
 * Each entry is 0x244 bytes: 4B type + 4B size + 0x23C payload.
 * ======================================================================== */

static void ring_reset(void)
{
    InterlockedExchange(&s_ring_write, 0);
    InterlockedExchange(&s_ring_read, 0);
    memset(s_ring, 0, sizeof(s_ring));
}

/**
 * Push a message into the ring buffer (called from worker thread).
 * If the ring is full, the oldest unread entry is silently overwritten.
 */
static void ring_push(uint32_t type, const void *payload, int size)
{
    LONG wr = InterlockedCompareExchange(&s_ring_write, 0, 0); /* read */
    LONG next = (wr + 1) % RING_ENTRY_COUNT;
    /* Note: if next == s_ring_read, ring is full -- overwrite oldest */

    RingEntry *e = &s_ring[wr % RING_ENTRY_COUNT];
    e->msg_type = type;
    if (size > (int)RING_PAYLOAD_MAX)
        size = (int)RING_PAYLOAD_MAX;
    e->msg_size = (uint32_t)size;
    if (payload && size > 0)
        memcpy(e->payload, payload, (size_t)size);
    else
        e->msg_size = 0;

    InterlockedExchange(&s_ring_write, next);
}

/**
 * Pop a message from the ring buffer (called from game thread).
 * Returns 1 if a message was dequeued, 0 if empty.
 * The caller receives a pointer into the ring entry payload -- valid until
 * the next ring_pop call.
 */
static int ring_pop(uint32_t *type, void **payload, int *size)
{
    LONG rd = InterlockedCompareExchange(&s_ring_read, 0, 0);
    LONG wr = InterlockedCompareExchange(&s_ring_write, 0, 0);
    if (rd == wr)
        return 0; /* empty */

    RingEntry *e = &s_ring[rd % RING_ENTRY_COUNT];
    if (type)    *type = e->msg_type;
    if (payload) *payload = e->payload;
    if (size)    *size = (int)e->msg_size;

    InterlockedExchange(&s_ring_read, (rd + 1) % RING_ENTRY_COUNT);
    return 1;
}

/* ========================================================================
 * Worker Thread
 *
 * Mirrors DirectPlayWorkerThreadProc at 0x1000c3e0.
 * WaitForMultipleObjects on {Receive, Stop}. On receive, pull all
 * pending messages from the transport layer and dispatch to handler.
 * On stop, exit cleanly.
 * ======================================================================== */

static DWORD WINAPI worker_thread_proc(LPVOID param)
{
    HANDLE wait_handles[EVT_COUNT];
    (void)param;

    TD5_LOG_I(NET_LOG, "Worker thread started");

    for (;;) {
        wait_handles[EVT_RECEIVE] = s_evt_receive;
        wait_handles[EVT_STOP]    = s_evt_stop;

        /* [round F FA] Wake at least every 100 ms for the heartbeat + the
         * start-handshake re-sends (ls_worker_service). */
        DWORD result = WaitForMultipleObjects(EVT_COUNT, wait_handles, FALSE, 100);

        if (result != WAIT_OBJECT_0 + EVT_STOP)
            ls_worker_service();

        if (result == WAIT_OBJECT_0 + EVT_STOP) {
            /* Stop event signaled -- exit thread */
            TD5_LOG_I(NET_LOG, "Worker thread stopping (stop event)");
            break;
        }

        if (result == WAIT_OBJECT_0 + EVT_RECEIVE) {
            /* Receive event signaled -- drain all pending messages.
             * +NET_TOKEN_SIZE: a DXPTYPE datagram arrives token-enveloped and is
             * stripped down to <=RING_ENTRY_SIZE in ws2_transport_recv. */
            uint8_t recv_buf[NET_MAX_DATAGRAM + NET_TOKEN_SIZE];
            uint32_t sender_id = 0;
            int bytes_read;

            if (s_receive_event_is_ws2 && s_ws2_socket != INVALID_SOCKET) {
                WSANETWORKEVENTS network_events;
                if (WSAEnumNetworkEvents(s_ws2_socket, (WSAEVENT)s_evt_receive, &network_events) == 0) {
                    if (network_events.lNetworkEvents & FD_CLOSE) {
                        s_connection_lost = 1;
                    }
                }
            }

            while (s_transport_recv &&
                   (bytes_read = s_transport_recv(&sender_id, recv_buf, sizeof(recv_buf))) > 0)
            {
                handle_app_message(sender_id, recv_buf, bytes_read);
            }

            /* Reset the receive event (auto-reset events do this automatically,
               but manual-reset needs explicit reset -- transport backend signals
               when more data arrives) */
            if (!s_receive_event_is_ws2) {
                ResetEvent(s_evt_receive);
            }
            continue;
        }

        /* WAIT_TIMEOUT or error -- check if we should exit */
        if (WaitForSingleObject(s_evt_stop, 0) == WAIT_OBJECT_0)
            break;
    }

    TD5_LOG_I(NET_LOG, "Worker thread exiting");
    return 0;
}

/* ========================================================================
 * Message Dispatcher
 *
 * Routes incoming wire messages to per-type handlers.
 * Mirrors HandleDirectPlayAppMessage at 0x1000c4d0.
 * ======================================================================== */

static void handle_app_message(uint32_t sender_id, const void *data, int size)
{
    const uint32_t *header;
    uint32_t msg_type;

    if (!data || size < 4)
        return;

    header = (const uint32_t *)data;
    msg_type = header[0];

    if (msg_type > NET_MSG_TYPE_MAX) {
        TD5_LOG_W(NET_LOG, "Unknown DXPTYPE %u from sender %u", msg_type, sender_id);
        return;
    }

    /* [round F FA] Host: any datagram from a joined client proves it is alive
     * (heartbeats keep coming while it loads its level). */
    if (s_is_host) {
        int hs = find_slot_by_id(sender_id);
        if (hs >= 0 && hs < TD5_NET_MAX_PLAYERS)
            InterlockedExchange(&s_ls_heard_ms[hs], (LONG)ls_now());
    }

    /* [ITEM 3 2026-06-16] On a client, any datagram is proof the host is still
     * alive (star topology -- clients only converse with the host). Stamp the
     * keepalive clock so the lobby watchdog can spot an ungraceful host quit. */
    if (s_is_client && !s_is_host) {
        uint32_t now = td5_plat_time_ms();
        if (now == 0) now = 1;   /* keep 0 reserved for "never seen" */
        s_client_last_host_ms = now;
    }

    /* Dispatch to typed handler */
    if (s_handlers[msg_type]) {
        s_handlers[msg_type](sender_id, data, size);
    }
}

/* ========================================================================
 * DXPTYPE Handlers (13 message types)
 * ======================================================================== */

/**
 * Type 0 -- DXPFRAME (0x80 bytes)
 *
 * Two roles:
 *   Client->Host: client submits its local controlBits for its slot
 *   Host->All:    host broadcasts merged frame with all slots' controlBits
 *
 * On the host side (receiving from clients):
 *   - Copy the sender's controlBits into s_player_sync_table[slot]
 *   - Mark that slot as received
 *   - If all active clients have submitted, signal FrameAck
 *
 * On the client side (receiving host broadcast):
 *   - Copy all controlBits[0..5] into s_player_sync_table
 *   - Copy frameDeltaTime
 *   - Validate syncSequence
 *   - Signal FrameAck
 */
static void handle_frame(uint32_t sender, const void *data, int size)
{
    const TD5_NetFrame *frame;

    if (size < (int)sizeof(TD5_NetFrame))
        return;

    frame = (const TD5_NetFrame *)data;

    /* [round F FA, proto v3] Round-numbered path. The sender's slot comes from
     * its source address (ws2_transport_recv validated it), never from the
     * packet, so a client can only submit for its own slot. */
    if (net_ls_reliable()) {
        uint32_t r = frame->sync_sequence;   /* client->host: the broadcast it waits for */
        if (s_is_host) {
            int slot = find_slot_by_id(sender);
            TD5_NetFrame resend[8];
            int nresend = 0, stored = 0, k;
            uint32_t bit, cur, first, count, t;
            LONG rjs;
            if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS || slot == s_local_slot)
                return;
            bit = 1u << slot;
            rjs = s_ls_rj_state[slot];
            t = (uint32_t)s_ls_rj_takeover[slot];
            /* dropped: ignored for the rest of the race, except a rejoiner's
             * inputs for its takeover round on (input delay sends them early) */
            if (((uint32_t)s_ls_dropped & bit) && rjs != RJ_SCHEDULED)
                return;
            first = frame->in_first;
            count = frame->in_count;
            if (count > TD5_NETFRAME_IN_MAX) count = TD5_NETFRAME_IN_MAX;
            ls_lock();
            cur = s_sync_sequence;
            for (k = 0; k < (int)count; k++) {
                uint32_t rr = first + (uint32_t)k, have;
                if (rr < cur || rr >= cur + LS_IN_RING - 1u) continue;
                if (((uint32_t)s_ls_dropped & bit) && rr < t) continue;
                if (ls_in_get(slot, rr, &have)) continue;
                ls_in_put(slot, rr, frame->in_bits[k]);
                stored++;
            }
            if (frame->action)
                InterlockedExchange(&s_ls_slot_action[slot], (LONG)frame->action);
            if (stored) {
                if (ls_host_wait_mask() == 0)
                    SetEvent(s_evt_frame_ack);
            } else if (r >= cur) {
                s_ls_stats.dup_in++;
            }
            /* [round G GB item 3] with input delay a client's frames run up to delay
             * rounds ahead of the broadcasts it has, by design: re-send only when it
             * asks again (a timed-out re-send) or is further behind than that */
            if (r < cur && ((frame->flags & TD5_NETFRAME_F_RESEND) || r + (uint32_t)s_ls_delay + 1u < cur)) {
                /* That client is still on round r: it missed broadcast r (and
                 * maybe the next ones). Re-send them from the round store. */
                uint32_t q;
                if (s_ls_stats.stale_replies < 6)
                    TD5_LOG_I(NET_LOG, "lockstep: slot %d waits for round %u while collecting %u "
                              "(flags 0x%X) -> re-send from %u", slot, (unsigned)r,
                              (unsigned)cur, (unsigned)frame->flags, (unsigned)r);
                for (q = r; q < cur && nresend < 8; q++) {
                    LsRound rec;
                    if (!ls_store_get(q, &rec)) break;
                    ls_frame_from(q, &rec, &resend[nresend]);
                    resend[nresend].flags |= TD5_NETFRAME_F_RESEND;
                    nresend++;
                }
                if (nresend) s_ls_stats.stale_replies++;
            }
            ls_unlock();
            for (k = 0; k < nresend && s_transport_send; k++)
                s_transport_send(sender, &resend[k], FRAME_MSG_SIZE);
        } else {
            uint32_t cur = *(volatile uint32_t *)&s_sync_sequence;
            if (r < cur || ls_store_has(r)) {
                s_ls_stats.dup_in++;                  /* duplicate / re-sent copy */
            } else if (r - cur >= LS_STORE_CAP - LS_STORE_CHUNK) {
                if (s_ls_stats.future_drops++ < 4)
                    TD5_LOG_W(NET_LOG, "lockstep: ignored broadcast for round %u, expecting %u",
                              (unsigned)r, (unsigned)cur);
            } else {
                LsRound rec;
                int i;
                memset(&rec, 0, sizeof(rec));
                for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) rec.bits[i] = frame->control_bits[i];
                rec.dt          = frame->frame_delta_time;
                rec.dropped     = frame->dropped_mask;
                rec.action      = frame->action;
                rec.action_arg  = frame->action_arg;
                rec.rejoin_mask = frame->rejoin_mask;
                ls_store_put(r, &rec);
                if (s_cl_rj && (LONG)(r + 1u) > s_cl_rj_latest)
                    InterlockedExchange(&s_cl_rj_latest, (LONG)(r + 1u));
                SetEvent(s_evt_frame_ack);
            }
        }
        return;
    }

    if (s_is_host) {
        /* Host receiving a client's input submission */
        int slot = find_slot_by_id(sender);
        if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS)
            return;

        /* Store client's input for their slot */
        s_player_sync_table[slot] = frame->control_bits[slot];
        s_player_sync_received[slot] = 1;

        /* Check if all active remote players have submitted */
        {
            int all_received = 1;
            int i;
            for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
                if (i == s_local_slot) continue;
                if (!s_roster[i].active) continue;
                if (!s_player_sync_received[i]) {
                    all_received = 0;
                    break;
                }
            }
            if (all_received) {
                SetEvent(s_evt_frame_ack);
            }
        }
    } else {
        /* Client receiving host's authoritative broadcast */
        int i;
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            s_player_sync_table[i] = frame->control_bits[i];
        }
        s_received_frame_dt = frame->frame_delta_time;

        /* Validate sync sequence */
        if (frame->sync_sequence != s_sync_sequence) {
            TD5_LOG_W(NET_LOG, "Sync sequence mismatch: expected %u, got %u",
                      s_sync_sequence, frame->sync_sequence);
        }
        s_sync_sequence = frame->sync_sequence + 1;

        /* Signal that authoritative frame data is available */
        SetEvent(s_evt_frame_ack);
    }
}

/**
 * Type 1 -- DXPDATA (variable size)
 * General data payload -- frontend lobby opcodes, status updates.
 * Layout: [4B type=1] [4B payload_size] [N payload_data]
 * Queued into ring buffer for game-thread consumption.
 */
static void handle_data(uint32_t sender, const void *data, int size)
{
    (void)sender;
    if (size > 8) {
        const uint8_t *p = (const uint8_t *)data;
        uint32_t payload_size = *(const uint32_t *)(p + 4);
        if (payload_size > (uint32_t)(size - 8))
            payload_size = (uint32_t)(size - 8);
        ring_push(TD5_DXPDATA, p + 8, (int)payload_size);
        /* [2026-06-19] Wake a blocked lockstep wait on a race-exit control
         * message: 0x17 (RACE_LEFT / back-to-lobby) or 0x19 (host restart).
         * These ride the DXPDATA ring and are drained at the TOP of the game
         * thread's net-sync -- but while it is blocked waiting for a FRAME the
         * departing peer has stopped sending, it would sit out the full ~20s
         * SYNC_TIMEOUT and then fall through to the MENU. Signalling here lets it
         * wake within a frame, consume the last bits for one tick, and drain the
         * message on the next sync -> a clean, prompt back-to-lobby. */
        if (payload_size >= 1 && s_evt_frame_ack &&
            (p[8] == 0x17 || p[8] == 0x19))
            SetEvent(s_evt_frame_ack);
    } else {
        ring_push(TD5_DXPDATA, NULL, 0);
    }
}

/**
 * Type 2 -- DXPCHAT (variable size)
 * Chat text message. Layout: [4B type=2] [N null-terminated string]
 * Queued into ring buffer.
 */
static void handle_chat(uint32_t sender, const void *data, int size)
{
    (void)sender;
    if (size > 4) {
        const uint8_t *p = (const uint8_t *)data;
        ring_push(TD5_DXPCHAT, p + 4, size - 4);
    }
}

/**
 * Type 3 -- DXPDATA_TARGETED (variable size)
 * Same layout as DXPDATA but queued with a distinct type so the game
 * thread can differentiate targeted vs broadcast data messages.
 */
static void handle_data_targeted(uint32_t sender, const void *data, int size)
{
    (void)sender;
    if (size > 8) {
        const uint8_t *p = (const uint8_t *)data;
        uint32_t payload_size = *(const uint32_t *)(p + 4);
        if (payload_size > (uint32_t)(size - 8))
            payload_size = (uint32_t)(size - 8);
        ring_push(TD5_DXPDATA_TARGETED, p + 8, (int)payload_size);
    } else {
        ring_push(TD5_DXPDATA_TARGETED, NULL, 0);
    }
}

/* [SEC 2026-06-15] Publish the race config under the seqlock so a reader on the
 * game thread (td5_net_get_race_config) can never observe a half-written struct
 * torn by the worker thread mid-memcpy. Single writer per machine (host: game
 * thread via td5_net_send; client: worker thread via handle_start). */
static void race_config_publish(const void *src)
{
    InterlockedIncrement(&s_race_config_seq);            /* enter write (odd)  */
    memcpy(&s_race_config, src, sizeof(s_race_config));
    s_race_config_valid = 1;
    InterlockedIncrement(&s_race_config_seq);            /* leave write (even) */
}

/* [MP RESTART RE-ROLL 2026-07-04] See td5_net.h. Same seqlock-protected write
 * pattern as race_config_publish, but touches ONLY rng_seed -- track/cars/
 * mode_config stay exactly as archived from the original DXPSTART, so a
 * RESTART still re-runs the same track/cars/opponents while its RNG-seeded
 * picks (cop-chase cop, wheel styles, traffic pattern) draw fresh, matching
 * local MP's existing GetTickCount()-per-restart behaviour. */
/* [round G GB item 3] the race's input delay, from the host's decision at the
 * last ACK (host) or the START_CONFIRM (client); same seqlock as the seed. */
static void ls_set_config_delay(int d)
{
    if (d < 0) d = 0;
    if (d > (int)TD5_NETFRAME_IN_MAX - 1) d = (int)TD5_NETFRAME_IN_MAX - 1;
    InterlockedIncrement(&s_race_config_seq);
    s_race_config.input_delay = d;
    InterlockedIncrement(&s_race_config_seq);
}

void td5_net_update_race_seed(uint32_t new_seed)
{
    InterlockedIncrement(&s_race_config_seq);            /* enter write (odd)  */
    s_race_config.rng_seed = new_seed;
    InterlockedIncrement(&s_race_config_seq);            /* leave write (even) */
}

/* [NET PROTO PHASE 0 2026-08-19] Set when a client parses a DXPSTART it must
 * not act on. Written on the worker thread, read by the game thread; a plain
 * int is enough (single writer, single reader, one word). */
static volatile LONG s_start_reject_reason = 0;

int td5_net_get_start_reject_reason(void)
{
    return (int)InterlockedCompareExchange(&s_start_reject_reason, 0, 0);
}

void td5_net_clear_start_reject(void)
{
    InterlockedExchange(&s_start_reject_reason, 0);
}

uint32_t td5_net_track_fingerprint(int track_index)
{
    /* Custom slots (37+) are per-machine: the same index is a different track
     * on a peer with a different manifest, so hash the manifest entry. */
    if (track_index >= TD5_CUSTOM_TRACK_SLOT_BASE) {
        unsigned int fp = td5_track_registry_fingerprint_for_slot(track_index);
        /* No entry at that slot on THIS machine -- the host has a custom track
         * we simply do not have. Distinct from any real fingerprint. */
        return fp ? (uint32_t)fp : 0xFFFFFFFFu;
    }
    /* Native / cup / TD6 slots come from compiled-in tables, so the index
     * alone is a complete identity. Offset so it can never collide with a
     * registry FNV value of the same magnitude by accident. */
    return 0x4E415400u ^ (uint32_t)track_index;   /* "NAT\0" ^ index */
}

/**
 * Type 4 -- DXPSTART (4 bytes)
 * Host signals race start to each client.
 * Client responds with ACK_REPLY (type 6).
 * Queued so game thread can transition to race.
 */
static void handle_start(uint32_t sender, const void *data, int size)
{
    (void)sender;

    /* [round F FA] The host re-sends DXPSTART until we ACK it. A copy that
     * lands after our ACK only needs the ACK again (it was lost); one that
     * lands after START_CONFIRM is stale. Neither re-publishes the config or
     * re-queues the start for the lobby. */
    if (net_ls_reliable() && !s_is_host) {
        if (s_active) {
            s_ls_stats.dup_in++;
            return;
        }
        if (s_ls_cl_start_acked) {
            uint32_t one = TD5_DXPACK_REPLY;
            s_ls_stats.dup_in++;
            if (s_transport_send) s_transport_send(0, &one, 4);
            return;
        }
    }

    TD5_LOG_I(NET_LOG, "Received DXPSTART");

    /* S31: the payload (after the type dword) carries the host's race config
     * -- adopt it so this machine launches the same track/cars/seed. */
    if (data && size >= 4 + (int)sizeof(TD5_NetRaceConfig)) {
        race_config_publish((const uint8_t *)data + 4);
        /* [round F FA, proto v5] Adopt the host's race roster (see roster_mask
         * in td5_net.h): the slots every peer marks human at InitRace. */
        if (!s_is_host && s_race_config.proto_version == (uint32_t)TD5_NET_PROTO_VERSION) {
            uint32_t m = s_race_config.roster_mask;
            int i, n = 0;
            for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
                int on = (m >> i) & 1u;
                if (on && s_roster[i].id == 0) s_roster[i].id = (uint32_t)(i + 1);
                s_roster[i].active = on ? 1u : 0u;
                n += on;
            }
            s_player_count = n;
            TD5_LOG_I(NET_LOG, "DXPSTART roster: mask 0x%X (%d players)", (unsigned)m, n);
        }
        TD5_LOG_I(NET_LOG, "DXPSTART config: seed=0x%08X track=%d dir=%d",
                  s_race_config.rng_seed, s_race_config.track_index,
                  s_race_config.reverse_direction);

        /* [NET PROTO PHASE 0] Last line of defence before the sim starts.
         * The join gate already refused mismatched builds, so reaching either
         * branch here means something got past it (host rebuilt mid-session,
         * custom manifest changed since the lobby). Refuse rather than start a
         * race that is guaranteed to desync. */
        if (s_race_config.proto_version != (uint32_t)TD5_NET_PROTO_VERSION) {
            TD5_LOG_E(NET_LOG, "DXPSTART REFUSED: host proto v%u, ours v%d",
                      (unsigned)s_race_config.proto_version, TD5_NET_PROTO_VERSION);
            InterlockedExchange(&s_start_reject_reason, WS2_NAK_VERSION);
        } else {
            uint32_t local_fp = td5_net_track_fingerprint(s_race_config.track_index);
            if (local_fp != s_race_config.track_fingerprint) {
                TD5_LOG_E(NET_LOG,
                          "DXPSTART REFUSED: track %d identity mismatch "
                          "(host fp=0x%08X, ours=0x%08X)",
                          s_race_config.track_index,
                          (unsigned)s_race_config.track_fingerprint,
                          (unsigned)local_fp);
                InterlockedExchange(&s_start_reject_reason, WS2_NAK_TRACK);
            }
        }
    } else {
        TD5_LOG_W(NET_LOG, "DXPSTART without race config (size=%d)", size);
    }

    /* Queue for game thread */
    ring_push(TD5_DXPSTART, NULL, 0);

    /* Reply with a SINGLE ACK_REPLY to the host. (A previous version also
     * called send_to_player(own id, ...), which the client-side address
     * fallback ALSO routed to the host -- with >=2 clients the resulting
     * double-ACK could zero the host's pending-ack counter before every
     * client had actually acked.) */
    if (!s_is_host && s_transport_send) {
        uint32_t one[1] = { TD5_DXPACK_REPLY };
        s_transport_send(0, one, 4); /* id 0 routes to the host on clients */
        /* [round F FA] the worker re-sends it until START_CONFIRM lands */
        s_ls_cl_ack_last_ms = ls_now();
        s_ls_cl_ack_resends = 0;
        InterlockedExchange(&s_ls_cl_start_acked, 1);
    }
}

/**
 * Type 5 -- DXPACK_REQUEST (4 bytes)
 * Host requests acknowledgement from client.
 * Client auto-replies with ACK_REPLY (type 6).
 */
static void handle_ack_request(uint32_t sender, const void *data, int size)
{
    (void)sender;
    (void)data;
    (void)size;

    TD5_LOG_D(NET_LOG, "Received DXPACK_REQUEST");

    if (!s_is_host) {
        /* Send ACK_REPLY back to host */
        uint32_t buf[1] = { TD5_DXPACK_REPLY };
        if (s_transport_send)
            s_transport_send(sender, buf, 4);
    }
}

/**
 * Type 6 -- DXPACK_REPLY (4 bytes)
 * Client sends acknowledgement to host.
 * Host decrements pending ack counter; when all received, signals.
 */
static void handle_ack_reply(uint32_t sender, const void *data, int size)
{
    (void)sender;
    (void)data;
    (void)size;

    TD5_LOG_D(NET_LOG, "Received DXPACK_REPLY from %u", sender);

    /* [round F FA] Per-slot ACK set instead of a counter: the client re-sends
     * its ACK until START_CONFIRM arrives, so duplicates are normal. An ACK
     * after the lockstep started means that client lost the CONFIRM. */
    if (s_is_host && net_ls_reliable()) {
        int slot = find_slot_by_id(sender);
        uint32_t bit, left;
        if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS || slot == s_local_slot)
            return;
        bit = 1u << slot;
        if (s_active) {
            uint32_t confirm[2] = { TD5_DXPSTART_CONFIRM, 0 };
            /* [round G GB item 1] a rejoiner loaded the race: it replays from here */
            if (InterlockedCompareExchange(&s_ls_rj_state[slot], RJ_SYNCING, RJ_STARTING) == RJ_STARTING) {
                InterlockedExchange(&s_ls_heard_ms[slot], (LONG)ls_now());
                TD5_LOG_I(NET_LOG, "lockstep: slot %d (%s) rejoiner ACKed the race at round %u: replaying",
                          slot, s_roster[slot].name, (unsigned)s_sync_sequence);
            } else {
                s_ls_stats.start_resends++;
            }
            confirm[1] = (uint32_t)s_ls_delay;   /* [round G GB item 3] this race's input delay */
            if (s_transport_send) s_transport_send(sender, confirm, 8);
            return;
        }
        if (!((uint32_t)s_ls_start_unacked & bit))
            return;                                   /* duplicate, or not this race */
        /* [round G GB item 3] the START -> ACK round trip is one more measurement of
         * this client's link, taken right before the race (the lobby pings may be few) */
        s_slot_start_rtt[slot] = (int)ls_since(ls_now(), s_ls_start_last_ms);
        left = (uint32_t)InterlockedAnd(&s_ls_start_unacked, ~(LONG)bit) & ~bit;
        TD5_LOG_I(NET_LOG, "DXPACK_REPLY: slot %d acked (waiting on 0x%X)", slot, (unsigned)left);
        if (left == 0) {
            uint32_t confirm[2] = { TD5_DXPSTART_CONFIRM, 0 };
            confirm[1] = (uint32_t)net_pick_input_delay();   /* [round G GB item 3] decided now */
            ls_set_config_delay((int)confirm[1]);
            ls_begin_lockstep();
            s_sync_sequence = 0;
            s_active = 1;
            send_to_all(TD5_DXPSTART_CONFIRM, confirm, 8);
            SetEvent(s_evt_sync);
        }
        return;
    }

    if (s_is_host) {
        s_pending_ack_count--;
        if (s_pending_ack_count <= 0) {
            /* All clients have acked -- broadcast START_CONFIRM */
            uint32_t confirm[1] = { TD5_DXPSTART_CONFIRM };
            send_to_all(TD5_DXPSTART_CONFIRM, confirm, 4);

            /* Enable frame sync */
            s_active = 1;
            s_sync_sequence = 0;

            /* Signal sync event */
            SetEvent(s_evt_sync);
        }
    }
}

/**
 * Type 7 -- DXPSTART_CONFIRM (4 bytes)
 * Host confirms all clients are ready; race begins.
 * Sets sync active flag and signals sync event.
 */
static void handle_start_confirm(uint32_t sender, const void *data, int size)
{
    (void)sender;
    (void)data;
    (void)size;

    /* [round F FA] A re-sent CONFIRM after we started must not reset the
     * running round to 0 (that froze the race on the next broadcast). */
    if (net_ls_reliable()) {
        if (s_active || s_is_host) {
            s_ls_stats.dup_in++;
            return;
        }
        if (data && size >= 8)   /* [round G GB item 3] the race's input delay rides the CONFIRM */
            ls_set_config_delay((int)((const uint32_t *)data)[1]);
        ls_begin_lockstep();
        InterlockedExchange(&s_ls_cl_start_acked, 0);
        s_client_last_host_ms = ls_now();
    }

    TD5_LOG_I(NET_LOG, "Received DXPSTART_CONFIRM -- race starting");

    s_sync_sequence = 0;
    s_active = 1;

    /* Queue for game thread */
    ring_push(TD5_DXPSTART_CONFIRM, NULL, 0);

    /* Signal sync event to unblock any waiting code */
    SetEvent(s_evt_sync);
}

/**
 * Type 8 -- DXPROSTER (0x34 = 52 bytes)
 * Roster snapshot broadcast by host on join/leave/migration.
 * Layout: [4B type=8] [6x4B player_ids] [6x4B active_flags] [4B host_id]
 */
static void handle_roster(uint32_t sender, const void *data, int size)
{
    const TD5_NetRoster *roster;
    int i;

    (void)sender;

    if (size < (int)sizeof(TD5_NetRoster))
        return;

    /* [round F FA] The race roster came with DXPSTART; a late (delayed or
     * re-ordered) lobby roster must not change it under the sim. */
    if (net_ls_reliable() && !s_is_host && (s_active || s_ls_cl_start_acked)) {
        TD5_LOG_W(NET_LOG, "DXPROSTER ignored: race starting or running");
        return;
    }

    roster = (const TD5_NetRoster *)data;

    s_player_count = 0;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        s_roster[i].id     = roster->player_ids[i];
        s_roster[i].active = roster->active_flags[i];
        if (s_roster[i].active)
            s_player_count++;

        /* Detect if we are the host (host_id matches our slot's id) */
        if (s_roster[i].active && s_roster[i].id == roster->host_id) {
            if (i == s_local_slot) {
                if (!s_is_host) {
                    TD5_LOG_I(NET_LOG, "Host migration: we are now host (slot %d)", i);
                }
                s_is_host = 1;
            }
        }
    }

    /* Queue for game thread */
    ring_push(TD5_DXPROSTER, (const uint8_t *)data + 4, size - 4);
}

/* Host: free a client's roster slot and tell everyone (lobby, or after a race
 * for a slot that left / was dropped mid-race). */
static void host_remove_slot(int slot)
{
    int i, n = 0;
    if (slot <= 0 || slot >= TD5_NET_MAX_PLAYERS) return;
    s_roster[slot].active  = 0;
    s_roster[slot].id      = 0;
    s_roster[slot].name[0] = '\0';
    s_ws2_peer_valid[slot] = 0;
    s_slot_car[slot]   = -1;
    s_slot_paint[slot] = 0;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        if (s_roster[i].active) n++;
    s_player_count = n;
    s_slot_td6_color[slot] = -1;
    s_slot_td6_color2[slot] = -1;
    s_slot_td6_pattern[slot] = 0;
    ws2_broadcast_roster_info();
}

/**
 * [round F FA, proto v3] Type 13 -- DXPHEARTBEAT (16 bytes):
 * [type][round][wait_mask][0]. Liveness is stamped in handle_app_message for
 * any datagram; a client also keeps the host's wait mask for the
 * WAITING FOR <name> overlay. Source-validated like every DXPTYPE (a client
 * only accepts it from the dialled host).
 */
static void handle_heartbeat(uint32_t sender, const void *data, int size)
{
    const uint32_t *hb = (const uint32_t *)data;
    (void)sender;
    if (size < 16 || s_is_host)
        return;
    InterlockedExchange(&s_ls_host_wait_mask, (LONG)hb[2]);
}

/**
 * [round G GB, proto v8] Type 15 -- DXPHISTREQ (16 bytes), rejoiner -> host:
 * [type][from][ready_round or 0xFFFFFFFF][0]. The host answers with up to
 * LS_HIST_BURST DXPHIST datagrams of merged rounds from `from` (fewer when it
 * has not merged that many yet; one header-only datagram when the rejoiner is
 * live). Only a slot in a rejoin gets an answer (token + address checked like
 * every DXPTYPE, and the slot comes from the address).
 */
static void handle_hist_req(uint32_t sender, const void *data, int size)
{
    const uint32_t *q = (const uint32_t *)data;
    uint8_t pkt[24 + LS_HIST_PER_DGRAM * sizeof(LsRound)];
    uint32_t from, latest, t;
    int slot, b;
    LONG st;
    if (!s_is_host || size < 16) return;
    slot = find_slot_by_id(sender);
    if (slot <= 0 || slot >= TD5_NET_MAX_PLAYERS || slot == s_local_slot) return;
    if (!s_active) {   /* [round G GB] the race ended while this player replayed it: say so */
        if ((uint32_t)s_ls_rj_over_mask & (1u << slot)) {
            uint32_t hdr[6] = { TD5_DXPHIST, 0, 0, 0, LS_HIST_RACE_OVER, 0 };
            hdr[3] = s_sync_sequence;
            if (s_transport_send) s_transport_send(sender, hdr, (int)sizeof(hdr));
        }
        return;
    }
    st = s_ls_rj_state[slot];
    /* a rejoiner, or a slot that took its car back while it still fills a gap in
     * its replay (under loss the takeover round can come first; it must not hang) */
    if (st < RJ_SYNCING && ((uint32_t)s_ls_dropped & (1u << slot))) return;
    from = q[1];
    if (q[2] != 0xFFFFFFFFu && st == RJ_SYNCING && !s_ls_rj_ready[slot]) {
        InterlockedExchange(&s_ls_rj_ready[slot], 1);
        {
            uint32_t el = ls_since(ls_now(), s_ls_rj_accept_ms[slot]);
            uint32_t ran = s_sync_sequence - s_ls_rj_accept_round[slot];
            TD5_LOG_I(NET_LOG, "lockstep: slot %d rejoiner READY at its round %u (host round %u): "
                      "%u ms after the rejoin was accepted, the race went on %u rounds meanwhile (%.1f rounds/s)",
                      slot, (unsigned)q[2], (unsigned)s_sync_sequence, (unsigned)el, (unsigned)ran,
                      el ? ran * 1000.0 / el : 0.0);
        }
    }
    latest = *(volatile uint32_t *)&s_sync_sequence;    /* rounds merged so far */
    t = (st == RJ_SCHEDULED) ? (uint32_t)s_ls_rj_takeover[slot] : 0xFFFFFFFFu;
    for (b = 0; b < LS_HIST_BURST; b++) {
        uint32_t first = from + (uint32_t)(b * LS_HIST_PER_DGRAM), n = 0, hdr[6];
        while (n < LS_HIST_PER_DGRAM && first + n < latest) {
            LsRound rec;
            if (!ls_store_get(first + n, &rec)) break;
            memcpy(pkt + 24 + n * sizeof(LsRound), &rec, sizeof(LsRound));
            n++;
        }
        if (n == 0 && b > 0) break;
        hdr[0] = TD5_DXPHIST; hdr[1] = first; hdr[2] = n; hdr[3] = latest; hdr[4] = t;
        hdr[5] = (uint32_t)s_ls_delay;
        memcpy(pkt, hdr, sizeof(hdr));
        if (s_transport_send)
            s_transport_send(sender, pkt, (int)(24 + n * sizeof(LsRound)));
        if (n < LS_HIST_PER_DGRAM) break;
    }
}

/**
 * [round G GB, proto v8] Type 14 -- DXPHIST, host -> rejoiner:
 * [type][first][count][latest][takeover or 0xFFFFFFFF][delay][count x LsRound].
 * Stored in the round store like a broadcast; latest + takeover drive the
 * catch-up progress and the switch to live input.
 */
static void handle_hist(uint32_t sender, const void *data, int size)
{
    const uint32_t *h = (const uint32_t *)data;
    uint32_t first, n, k, cur;
    (void)sender;
    if (s_is_host || size < 24 || !s_cl_rj) return;
    first = h[1];
    n = h[2];
    if (n > LS_HIST_PER_DGRAM || size < (int)(24 + n * sizeof(LsRound))) return;
    if (h[4] == LS_HIST_RACE_OVER) {
        if (!s_cl_rj_over)
            TD5_LOG_W(NET_LOG, "lockstep: rejoin: the host says the race is over (it merged %u rounds)", (unsigned)h[3]);
        InterlockedExchange(&s_cl_rj_over, 1);
        SetEvent(s_evt_frame_ack);
        return;
    }
    if ((LONG)h[3] > s_cl_rj_latest) InterlockedExchange(&s_cl_rj_latest, (LONG)h[3]);
    if (h[4] != 0xFFFFFFFFu && s_cl_rj_takeover < 0) {
        InterlockedExchange(&s_cl_rj_takeover, (LONG)h[4]);
        TD5_LOG_I(NET_LOG, "lockstep: rejoin: the host gives me my car back at round %u", (unsigned)h[4]);
    }
    cur = *(volatile uint32_t *)&s_sync_sequence;
    for (k = 0; k < n; k++) {
        uint32_t r = first + k;
        LsRound rec;
        if (r < cur || r - cur >= LS_STORE_CAP - LS_STORE_CHUNK || ls_store_has(r)) continue;
        memcpy(&rec, (const uint8_t *)data + 24 + k * sizeof(LsRound), sizeof(rec));
        ls_store_put(r, &rec);
    }
    SetEvent(s_evt_frame_ack);
}

/**
 * Type 9 -- DXPDISCONNECT (4 bytes)
 * Explicit disconnect / connection-loss notification.
 * Sets connection_lost flag and queues for game thread.
 */
static void handle_disconnect(uint32_t sender, const void *data, int size)
{
    (void)data;
    (void)size;

    /* [S31] HOST receiving a CLIENT's disconnect (kick honoured, lobby exit,
     * app close): free that roster slot and tell everyone. Without this the
     * row lingered forever and a rejoin grabbed a NEW slot ("kicked player
     * still listed; 3 players after rejoining"). Only a CLIENT losing its
     * link to the host flags connection_lost. */
    if (s_is_host) {
        int slot = find_slot_by_id(sender);
        TD5_LOG_W(NET_LOG, "Received DXPDISCONNECT from id=%u (slot %d)",
                  sender, slot);
        /* [round F FA] Mid-race the roster must not change under the sim (the
         * host would see the slot vanish at a different tick than the
         * clients). Drop it through the lockstep instead (bits 0 from the next
         * merged round, on every peer) and clean the roster after the race. */
        if (s_active && net_ls_reliable() && slot > 0 && slot < TD5_NET_MAX_PLAYERS) {
            InterlockedOr(&s_ls_drop_req, (LONG)(1u << slot));
            InterlockedOr(&s_ls_leave_deferred, (LONG)(1u << slot));
            SetEvent(s_evt_frame_ack);
            ring_push(TD5_DXPDISCONNECT, NULL, 0);
            return;
        }
        if (slot > 0 && slot < TD5_NET_MAX_PLAYERS) {
            host_remove_slot(slot);
            /* Mid-race: the lockstep barrier may be blocked waiting on this
             * client's input. Wake it -- the freed slot is no longer counted,
             * so the host merges the remaining players and races on (the
             * window froze for the full 20 s timeout otherwise). */
            SetEvent(s_evt_frame_ack);
        }
        ring_push(TD5_DXPDISCONNECT, NULL, 0);
        return;
    }

    TD5_LOG_W(NET_LOG, "Received DXPDISCONNECT");

    s_connection_lost = 1;

    /* Queue for game thread */
    ring_push(TD5_DXPDISCONNECT, NULL, 0);
}

/**
 * Type 10 -- DXPRESYNCREQ (4 bytes)
 * Host initiates resync barrier. Received by clients.
 *
 * Handler:
 *   1. Increment s_sync_generation (this client needs to drain a generation)
 *   2. If waiting on sync barrier, signal sync event
 *   3. If waiting on frame ack, signal frame ack event
 *
 * This wakes up any client blocked in HandlePadClient so it can enter
 * the resync drain loop.
 */
static void handle_resync_req(uint32_t sender, const void *data, int size)
{
    (void)sender;
    (void)data;
    (void)size;

    TD5_LOG_I(NET_LOG, "Received DXPRESYNCREQ");

    /* [round F FA] no mid-race barrier in reliable mode (see ls_begin_lockstep) */
    if (net_ls_reliable() && s_active) {
        TD5_LOG_W(NET_LOG, "DXPRESYNCREQ ignored: lockstep running (reliable mode)");
        return;
    }

    InterlockedIncrement(&s_sync_generation);

    if (s_waiting_for_sync_barrier)
        SetEvent(s_evt_sync);

    if (s_waiting_for_frame_ack)
        SetEvent(s_evt_frame_ack);
}

/**
 * Type 11 -- DXPRESYNC (4 bytes)
 * Client responds to host's resync request.
 * Only processed on host side.
 *
 * Handler (host):
 *   1. Decrement pending ack count
 *   2. When all clients responded:
 *      - Send DXPRESYNCACK (type 12) to each active remote player
 *      - Signal sync event (unblocks host's barrier wait)
 *      - Reset pending count
 */
static void handle_resync(uint32_t sender, const void *data, int size)
{
    (void)sender;
    (void)data;
    (void)size;

    if (!s_is_host) return;

    TD5_LOG_D(NET_LOG, "Received DXPRESYNC from %u", sender);

    s_pending_ack_count--;
    if (s_pending_ack_count <= 0) {
        /* All clients responded -- send DXPRESYNCACK to each */
        int i;
        uint32_t ack_buf[1] = { TD5_DXPRESYNCACK };
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            if (i == s_local_slot) continue;
            if (!s_roster[i].active) continue;
            if (s_transport_send)
                s_transport_send(s_roster[i].id, ack_buf, 4);
        }

        /* Signal host's sync event */
        SetEvent(s_evt_sync);

        /* Reset for next potential barrier cycle */
        s_pending_ack_count = s_expected_ack_count;
    }
}

/**
 * Type 12 -- DXPRESYNCACK (4 bytes)
 * Host confirms resync complete. Received by clients.
 * Signals sync event to unblock client's barrier wait.
 */
static void handle_resync_ack(uint32_t sender, const void *data, int size)
{
    (void)sender;
    (void)data;
    (void)size;

    TD5_LOG_I(NET_LOG, "Received DXPRESYNCACK");

    /* Unblock client's HandlePadClient barrier wait */
    SetEvent(s_evt_sync);
}

/* ========================================================================
 * Internal Helpers
 * ======================================================================== */

/** Find the roster slot index for a given player ID. Returns -1 if not found. */
static int find_slot_by_id(uint32_t player_id)
{
    int i;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        if (s_roster[i].active && s_roster[i].id == player_id)
            return i;
    }
    return -1;
}

/** Count active remote players (active slots excluding local). */
static int count_active_remote_players(void)
{
    int count = 0, i;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        if (i == s_local_slot) continue;
        if (s_roster[i].active) count++;
    }
    return count;
}

/** Broadcast typed message to all players via transport (id=0 = broadcast). */
static void send_to_all(uint32_t type, const void *data, int size)
{
    (void)type;
    if (s_transport_send)
        s_transport_send(0, data, size);
}

/** Broadcast the full frame to all players. */
static void send_frame_to_all(const TD5_NetFrame *frame)
{
    if (s_transport_send)
        s_transport_send(0, frame, FRAME_MSG_SIZE);
}

/** Refresh the roster by querying the transport layer. */
static void refresh_roster(void)
{
    /* In the source port, roster is maintained by the host and distributed
       via DXPROSTER messages. This function is a no-op for the transport
       layer -- the host calls broadcast_roster() after any topology change. */
    TD5_LOG_D(NET_LOG, "Roster refresh requested");
}

/** Host: build and broadcast a DXPROSTER message to all players. */
static void broadcast_roster(void)
{
    TD5_NetRoster msg;
    int i;

    if (!s_is_host) return;

    memset(&msg, 0, sizeof(msg));
    msg.msg_type = TD5_DXPROSTER;

    s_player_count = 0;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        msg.player_ids[i]   = s_roster[i].id;
        msg.active_flags[i] = s_roster[i].active;
        if (s_roster[i].active) s_player_count++;
    }
    msg.host_id = s_roster[s_local_slot].id;

    send_to_all(TD5_DXPROSTER, &msg, sizeof(msg));
}

/* ========================================================================
 * Winsock2 UDP transport backend
 * ======================================================================== */

static int ws2_transport_init(void)
{
    WSADATA wsa_data;
    u_long nonblocking = 1;

    if (s_ws2_started) {
        return 1;
    }

    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
        TD5_LOG_E(NET_LOG, "WSAStartup failed");
        return 0;
    }

    s_ws2_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_ws2_socket == INVALID_SOCKET) {
        TD5_LOG_E(NET_LOG, "socket(AF_INET, SOCK_DGRAM) failed: %d", (int)WSAGetLastError());
        WSACleanup();
        return 0;
    }

    if (ioctlsocket(s_ws2_socket, FIONBIO, &nonblocking) != 0) {
        TD5_LOG_E(NET_LOG, "ioctlsocket(FIONBIO) failed: %d", (int)WSAGetLastError());
        closesocket(s_ws2_socket);
        s_ws2_socket = INVALID_SOCKET;
        WSACleanup();
        return 0;
    }

    s_ws2_event = WSACreateEvent();
    if (s_ws2_event == WSA_INVALID_EVENT) {
        TD5_LOG_E(NET_LOG, "WSACreateEvent failed: %d", (int)WSAGetLastError());
        closesocket(s_ws2_socket);
        s_ws2_socket = INVALID_SOCKET;
        WSACleanup();
        return 0;
    }

    if (WSAEventSelect(s_ws2_socket, s_ws2_event, FD_READ | FD_CLOSE) != 0) {
        TD5_LOG_E(NET_LOG, "WSAEventSelect failed: %d", (int)WSAGetLastError());
        WSACloseEvent(s_ws2_event);
        s_ws2_event = WSA_INVALID_EVENT;
        closesocket(s_ws2_socket);
        s_ws2_socket = INVALID_SOCKET;
        WSACleanup();
        return 0;
    }

    memset(&s_ws2_host_addr, 0, sizeof(s_ws2_host_addr));
    memset(s_ws2_peer_addrs, 0, sizeof(s_ws2_peer_addrs));
    memset(s_ws2_peer_valid, 0, sizeof(s_ws2_peer_valid));
    s_evt_receive = (HANDLE)s_ws2_event;
    s_receive_event_is_ws2 = 1;
    s_ws2_socket_bound = 0;
    s_ws2_started = 1;

    TD5_LOG_I(NET_LOG, "Winsock2 UDP backend initialized");
    return 1;
}

/* [round F FA] TD5RE_NET_BIND_ADDR: the local address EVERY netplay socket binds
 * (game, LAN browse, LAN discovery). Unset = all interfaces (real LAN / internet
 * play, unchanged). 127.0.0.1 = loopback only: Windows never asks to let the exe
 * through the firewall for a loopback-only socket, so the loopback harness (a new
 * exe path per run) raised no dialog; broadcasts go to 127.0.0.1 instead of the LAN
 * and UPnP is skipped. Read once; local-only (not in the join knob hash). */
static u_long net_bind_addr(void)
{
    static int init = 0;
    static u_long a = 0;   /* network order; 0 = INADDR_ANY */
    if (!init) {
        const char *e = getenv("TD5RE_NET_BIND_ADDR");
        init = 1;
        a = htonl(INADDR_ANY);
        if (e && e[0]) {
            u_long v = inet_addr(e);
            if (v != INADDR_NONE) a = v;
            else TD5_LOG_W(NET_LOG, "TD5RE_NET_BIND_ADDR '%s' is not an IPv4 address: all interfaces", e);
        }
        TD5_LOG_I(NET_LOG, "netplay sockets bind %s%s",
                  a == htonl(INADDR_ANY) ? "all interfaces" : e,
                  (a == htonl(INADDR_LOOPBACK)) ? " (loopback only: no LAN broadcast, no UPnP)" : "");
    }
    return a;
}
static int net_bind_loopback(void)
{
    return net_bind_addr() == htonl(INADDR_LOOPBACK);
}

static int ws2_bind_socket(u_short port)
{
    SOCKADDR_IN local_addr;

    if (s_ws2_socket == INVALID_SOCKET) {
        return 0;
    }
    if (s_ws2_socket_bound) {
        return 1;
    }

    memset(&local_addr, 0, sizeof(local_addr));
    local_addr.sin_family = AF_INET;
    local_addr.sin_addr.s_addr = net_bind_addr();   /* [round F FA] */
    local_addr.sin_port = htons(port);

    if (bind(s_ws2_socket, (const struct sockaddr *)&local_addr, sizeof(local_addr)) == SOCKET_ERROR) {
        TD5_LOG_E(NET_LOG, "bind(%u) failed: %d", (unsigned)port, (int)WSAGetLastError());
        return 0;
    }

    s_ws2_socket_bound = 1;

    /* [round F FA] Windows reports an ICMP "port unreachable" for an earlier
     * sendto as WSAECONNRESET on the NEXT recvfrom of a UDP socket. One peer
     * that quit or crashed therefore made the host flag connection_lost and
     * abandon the race for everyone (a 3-player loopback run: client killed
     * -> host and the other client back at the menu). Turn the report off;
     * liveness (heartbeats + TD5RE_NET_DROP_MS) decides who is gone. */
    if (net_ls_reliable()) {
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
        BOOL report = FALSE;
        DWORD ret_bytes = 0;
        if (WSAIoctl(s_ws2_socket, SIO_UDP_CONNRESET, &report, sizeof(report),
                     NULL, 0, &ret_bytes, NULL, NULL) == SOCKET_ERROR)
            TD5_LOG_W(NET_LOG, "SIO_UDP_CONNRESET off failed: %d", (int)WSAGetLastError());
    }
    return 1;
}

static int ws2_transport_host(const char *name, int max_players)
{
    (void)name;
    (void)max_players;

    if (!ws2_bind_socket((u_short)s_game_port)) {
        TD5_LOG_E(NET_LOG, "Host: failed to bind game port %u", (unsigned)s_game_port);
        return 0;
    }

    memset(&s_ws2_host_addr, 0, sizeof(s_ws2_host_addr));
    s_ws2_host_addr.sin_family = AF_INET;
    s_ws2_host_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    s_ws2_host_addr.sin_port = htons((u_short)s_game_port);

    s_ws2_peer_addrs[0] = s_ws2_host_addr;
    s_ws2_peer_valid[0] = 1;

    /* LAN discovery beacon socket (session LISTING only -- the actual join now
       rides the game socket). Bound in both modes; harmless in Direct. */
    ws2_discovery_init();

    /* Our LAN IP, for display + the UPnP InternalClient value. */
    if (!td5_upnp_get_local_ip(s_local_ip, sizeof(s_local_ip)))
        s_local_ip[0] = '\0';

    /* S10: optional UPnP IGD port-mapping so a Direct-IP host is reachable
       across NAT without manual port forwarding. Best-effort; never fatal. */
    if (s_enable_upnp) {
        s_upnp_status = TD5_NET_UPNP_MAPPING;
        if (td5_upnp_map_port((uint16_t)s_game_port, 1 /*UDP*/, "TD5RE",
                              0 /*permanent lease*/) &&
            td5_upnp_verify_port((uint16_t)s_game_port, 1)) {
            s_upnp_status = TD5_NET_UPNP_MAPPED;
            s_upnp_mapped_port = (uint16_t)s_game_port;
            /* [2026-06-16] Double-NAT check. The mapping was accepted by the
             * nearest IGD, but if that router's OWN WAN IP is private (RFC1918
             * 10/8, 172.16/12, 192.168/16) or CGNAT (100.64/10), it sits behind
             * ANOTHER router (e.g. a TP-Link Deco behind a Movistar fiber modem)
             * -- so the port we just opened is NOT reachable from the internet.
             * UPnP only opens ONE hop; the upstream router needs its own forward.
             * Surface it as a distinct status instead of a misleading "opened". */
            if (td5_upnp_get_external_ip(s_external_ip, sizeof(s_external_ip)) &&
                net_ip_is_private(s_external_ip)) {
                s_upnp_status = TD5_NET_UPNP_DOUBLE_NAT;
                TD5_LOG_W(NET_LOG, "UPnP: UDP %u opened on router, but its WAN IP "
                          "%s is private -> double-NAT; forward on the upstream router too",
                          (unsigned)s_game_port, s_external_ip);
            } else {
                TD5_LOG_I(NET_LOG, "UPnP: UDP %u opened + verified on router (WAN %s)",
                          (unsigned)s_game_port,
                          s_external_ip[0] ? s_external_ip : "?");
            }
        } else if (td5_upnp_found_igd()) {
            /* The router answered SSDP but refused the mapping. Distinguish a
             * port collision (714/718 -- the port is already forwarded, usually
             * a leftover static rule in the router UI) from a generic refusal,
             * so the status text stops claiming "no router/IGD". */
            int f = td5_upnp_last_map_fault();
            if (f == 718 || f == 714 || f == 501) {
                s_upnp_status = TD5_NET_UPNP_PORT_CONFLICT;
                TD5_LOG_W(NET_LOG, "UPnP: UDP %u already forwarded on the router "
                          "(fault %d) -- remove that rule or pick another port",
                          (unsigned)s_game_port, f);
            } else {
                s_upnp_status = TD5_NET_UPNP_FAILED;
                TD5_LOG_W(NET_LOG, "UPnP: router refused UDP %u mapping (fault %d) "
                          "-- forward manually", (unsigned)s_game_port, f);
            }
        } else {
            s_upnp_status = TD5_NET_UPNP_FAILED;
            TD5_LOG_W(NET_LOG, "UPnP: no UPnP router found for UDP %u (manual forward needed)",
                      (unsigned)s_game_port);
        }
    } else {
        s_upnp_status = TD5_NET_UPNP_UNAVAILABLE;
    }

    TD5_LOG_I(NET_LOG, "Host: bound game port %u (mode=%s ip=%s)",
              (unsigned)s_game_port,
              s_conn_mode == TD5_NET_MODE_DIRECT ? "direct" : "lan",
              s_local_ip[0] ? s_local_ip : "?");
    return 1;
}

/* LAN join by enumerated session index: point at the discovered host's game
 * address and bind an ephemeral local game socket. The JOIN_REQ itself is sent
 * (and retried) by td5_net_join_session via ws2_send_join_request(). */
static int ws2_transport_join(int session_index)
{
    if (session_index < 0 || session_index >= s_enum_session_count) {
        TD5_LOG_E(NET_LOG, "Join: invalid session index %d", session_index);
        return 0;
    }

    if (!ws2_bind_socket(0)) {
        TD5_LOG_E(NET_LOG, "Join: failed to bind game socket");
        return 0;
    }

    s_ws2_host_addr = s_ws2_enum_host_addrs[session_index];
    s_ws2_peer_addrs[0] = s_ws2_host_addr;
    s_ws2_peer_valid[0] = 1;

    TD5_LOG_I(NET_LOG, "Join(LAN): host %s:%u",
              inet_ntoa(s_ws2_host_addr.sin_addr),
              (unsigned)ntohs(s_ws2_host_addr.sin_port));
    return 1;
}

/* Direct join by explicit IP[:port]: resolve, point at the host's game address,
 * and bind an ephemeral local game socket. JOIN_REQ sent by td5_net_join_direct. */
static int ws2_transport_join_direct(const char *host_ip, int game_port)
{
    SOCKADDR_IN addr;

    if (!host_ip || !host_ip[0])
        return 0;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)game_port);
    addr.sin_addr.s_addr = inet_addr(host_ip);
    if (addr.sin_addr.s_addr == INADDR_NONE) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host_ip, NULL, &hints, &res) != 0 || !res) {
            TD5_LOG_E(NET_LOG, "Join(direct): cannot resolve '%s'", host_ip);
            return 0;
        }
        addr.sin_addr = ((SOCKADDR_IN *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }

    if (!ws2_bind_socket(0)) {
        TD5_LOG_E(NET_LOG, "Join(direct): failed to bind game socket");
        return 0;
    }

    s_ws2_host_addr = addr;
    s_ws2_peer_addrs[0] = s_ws2_host_addr;
    s_ws2_peer_valid[0] = 1;

    TD5_LOG_I(NET_LOG, "Join(direct): host %s:%u", host_ip, (unsigned)game_port);
    return 1;
}

/* Broadcast the discovery QUERY (LAN broadcast + loopback for same-machine). */
static int ws2_browse_init(void)
{
    SOCKADDR_IN bind_addr;
    BOOL opt_broadcast = TRUE;
    u_long nonblocking = 1;

    if (s_ws2_browse_socket != INVALID_SOCKET)
        return 1;
    s_ws2_browse_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_ws2_browse_socket == INVALID_SOCKET)
        return 0;
    setsockopt(s_ws2_browse_socket, SOL_SOCKET, SO_BROADCAST,
               (const char *)&opt_broadcast, sizeof(opt_broadcast));
    ioctlsocket(s_ws2_browse_socket, FIONBIO, &nonblocking);
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = net_bind_addr();   /* [round F FA] */
    bind_addr.sin_port = 0;   /* ephemeral: replies come back uniquely to us */
    if (bind(s_ws2_browse_socket, (const struct sockaddr *)&bind_addr,
             (int)sizeof(bind_addr)) == SOCKET_ERROR) {
        closesocket(s_ws2_browse_socket);
        s_ws2_browse_socket = INVALID_SOCKET;
        return 0;
    }
    return 1;
}

static void ws2_send_disc_query(void)
{
    SOCKADDR_IN bcast_addr, lo_addr;
    DiscoveryMsg query;
    if (!ws2_browse_init())
        return;
    memset(&query, 0, sizeof(query));
    query.magic = WS2_DISCOVERY_MAGIC;
    query.disc_type = WS2_DISC_QUERY;

    memset(&bcast_addr, 0, sizeof(bcast_addr));
    bcast_addr.sin_family = AF_INET;
    bcast_addr.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    bcast_addr.sin_port = htons(WS2_DISCOVERY_PORT);
    if (!net_bind_loopback())   /* [round F FA] loopback-only: no LAN broadcast */
        sendto(s_ws2_browse_socket, (const char *)&query, sizeof(query), 0,
               (const struct sockaddr *)&bcast_addr, (int)sizeof(bcast_addr));

    memset(&lo_addr, 0, sizeof(lo_addr));
    lo_addr.sin_family = AF_INET;
    lo_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    lo_addr.sin_port = htons(WS2_DISCOVERY_PORT);
    sendto(s_ws2_browse_socket, (const char *)&query, sizeof(query), 0,
           (const struct sockaddr *)&lo_addr, (int)sizeof(lo_addr));
}

/* [PERF 2026-06-06] NON-BLOCKING incremental LAN discovery.
 *
 * The old version blocked the calling frame up to 500ms (a select-poll loop) — a
 * visible freeze on the SessionPicker entry frame, and the full 500ms when no host
 * answered (the common single-player case). Now the frontend calls this every frame
 * while the LAN browser is open and it never blocks: it (re)opens a ~2s discovery
 * window on first use / after a >1.5s idle gap, re-broadcasts the QUERY every 250ms
 * within that window so late-starting hosts are still found, and drains whatever has
 * arrived since the last call with a zero-timeout select. The session list fills in
 * live. Sessions are deduped by host address+port (the periodic rebroadcast makes a
 * host answer many times per window). Returns the current discovered count. */
static DWORD s_ws2_enum_win_start = 0;   /* GetTickCount of the active window, 0 = none */
static DWORD s_ws2_enum_last_bcast = 0;
static DWORD s_ws2_enum_last_call  = 0;
static DWORD s_ws2_enum_seen[MAX_ENUM_SESSIONS];  /* [S31] last ANNOUNCE per entry */

static int ws2_transport_enum(void)
{
    DWORD now;
    int i;

    if (!ws2_browse_init())
        return 0;
    now = GetTickCount();

    if (s_ws2_enum_win_start == 0 || (now - s_ws2_enum_last_call) > 1500) {
        /* Fresh open / refresh: reset the list and start a new discovery window. */
        s_enum_session_count = 0;
        memset(s_enum_sessions, 0, sizeof(s_enum_sessions));
        memset(s_ws2_enum_host_addrs, 0, sizeof(s_ws2_enum_host_addrs));
        s_ws2_enum_win_start = now;
        ws2_send_disc_query();
        s_ws2_enum_last_bcast = now;
    } else if ((now - s_ws2_enum_last_bcast) >= 250 &&
               (now - s_ws2_enum_win_start) < 2000) {
        ws2_send_disc_query();
        s_ws2_enum_last_bcast = now;
    } else if ((now - s_ws2_enum_last_bcast) >= 3000) {
        /* [S31] Steady-state auto-refresh: the browser stays open, so keep
         * asking every ~3 s -- a host that starts AFTER the window closed
         * still shows up without leaving and re-entering the screen. */
        ws2_send_disc_query();
        s_ws2_enum_last_bcast = now;
    }
    s_ws2_enum_last_call = now;

    /* Drain all responses currently waiting — NON-BLOCKING (zero-timeout select). */
    for (;;) {
        DiscoveryMsg resp;
        SOCKADDR_IN from_addr;
        int from_len = (int)sizeof(from_addr);
        int ret, dup, slot;
        fd_set readfds;
        struct timeval tv;

        FD_ZERO(&readfds);
        FD_SET(s_ws2_browse_socket, &readfds);
        tv.tv_sec = 0;
        tv.tv_usec = 0;
        if (select(0, &readfds, NULL, NULL, &tv) <= 0)
            break;

        ret = recvfrom(s_ws2_browse_socket, (char *)&resp, sizeof(resp), 0,
                       (struct sockaddr *)&from_addr, &from_len);
        /* [NET PROTO PHASE 0] Tolerate the shorter v0 ANNOUNCE so an older
         * host still APPEARS in the browser -- hiding it would look like the
         * session is down. The join gate is what rejects it, with a reason. */
        if (ret < WS2_DISCOVERY_MSG_V0_SIZE) continue;
        if (resp.magic != WS2_DISCOVERY_MAGIC) continue;
        if (resp.disc_type != WS2_DISC_ANNOUNCE) continue;
        if (resp.sealed) continue;

        /* Dedup by host address+game port (a host answers each rebroadcast).
         * A SAME-MACHINE host answers the browse query twice -- once via the
         * broadcast (reply sourced from the LAN adapter IP) and once via the
         * explicit loopback send (reply from 127.0.0.1) -- so an announce
         * whose source or stored twin is loopback with the same name+port is
         * the same session, not a second one. */
        dup = 0; slot = s_enum_session_count;
        for (i = 0; i < s_enum_session_count; i++) {
            int same_addr =
                (s_ws2_enum_host_addrs[i].sin_addr.s_addr == from_addr.sin_addr.s_addr &&
                 s_ws2_enum_host_addrs[i].sin_port == htons(resp.game_port));
            int loop_pair =
                ((s_ws2_enum_host_addrs[i].sin_addr.s_addr == htonl(INADDR_LOOPBACK) ||
                  from_addr.sin_addr.s_addr == htonl(INADDR_LOOPBACK)) &&
                 s_ws2_enum_host_addrs[i].sin_port == htons(resp.game_port) &&
                 strncmp(s_enum_sessions[i].name, resp.session_name,
                         sizeof(s_enum_sessions[i].name) - 1) == 0);
            if (same_addr || loop_pair) { slot = i; dup = 1; break; }
        }
        if (!dup && slot >= MAX_ENUM_SESSIONS) continue;   /* list full */

        strncpy(s_enum_sessions[slot].name, resp.session_name,
                sizeof(s_enum_sessions[slot].name) - 1);
        s_enum_sessions[slot].name[sizeof(s_enum_sessions[slot].name) - 1] = '\0';
        s_enum_sessions[slot].player_count = resp.player_count;
        s_enum_sessions[slot].max_players  = resp.max_players;
        s_enum_sessions[slot].game_type    = resp.game_type;
        s_ws2_enum_host_addrs[slot] = from_addr;
        s_ws2_enum_host_addrs[slot].sin_port = htons(resp.game_port);
        s_ws2_enum_seen[slot] = now;

        if (!dup) {
            TD5_LOG_I(NET_LOG, "Enum: found session \"%s\" (%u/%u)",
                      resp.session_name, resp.player_count, resp.max_players);
            s_enum_session_count++;
        }
    }

    /* [S31] Expire entries whose host stopped answering (~3 missed refresh
     * cycles) so a closed session drops off the auto-refreshing list. Only
     * meaningful in the steady state -- during the initial window every
     * entry is younger than the threshold anyway. */
    for (i = 0; i < s_enum_session_count; ) {
        if ((now - s_ws2_enum_seen[i]) > 10000) {
            int k;
            TD5_LOG_I(NET_LOG, "Enum: session \"%s\" expired (host silent)",
                      s_enum_sessions[i].name);
            for (k = i; k < s_enum_session_count - 1; k++) {
                s_enum_sessions[k]       = s_enum_sessions[k + 1];
                s_ws2_enum_host_addrs[k] = s_ws2_enum_host_addrs[k + 1];
                s_ws2_enum_seen[k]       = s_ws2_enum_seen[k + 1];
            }
            s_enum_session_count--;
        } else {
            i++;
        }
    }
    return s_enum_session_count;
}

static uint32_t ws2_resolve_sender_id(const SOCKADDR_IN *addr)
{
    int i;

    if (!addr) {
        return 0;
    }

    /* First pass: exact match on existing peer addresses */
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        if (!s_ws2_peer_valid[i]) {
            continue;
        }
        if (s_ws2_peer_addrs[i].sin_port == addr->sin_port &&
            s_ws2_peer_addrs[i].sin_addr.s_addr == addr->sin_addr.s_addr) {
            if (s_roster[i].id != 0) {
                return s_roster[i].id;
            }
            return (uint32_t)(i + 1);
        }
    }

    /* Check against host address */
    if (addr->sin_port == s_ws2_host_addr.sin_port &&
        addr->sin_addr.s_addr == s_ws2_host_addr.sin_addr.s_addr) {
        return 1;
    }

    /* Second pass (host only): match by IP only -- the peer's game-socket port
       may differ from the discovery-socket port we stored during join handling.
       Update the stored port to the actual game-socket port when found. */
    if (s_is_host) {
        for (i = 1; i < TD5_NET_MAX_PLAYERS; i++) {
            if (!s_ws2_peer_valid[i] || !s_roster[i].active)
                continue;
            if (s_ws2_peer_addrs[i].sin_addr.s_addr == addr->sin_addr.s_addr) {
                /* Update port to the actual game-socket port */
                s_ws2_peer_addrs[i].sin_port = addr->sin_port;
                TD5_LOG_D(NET_LOG, "Updated peer slot %d port to %u",
                          i, (unsigned)ntohs(addr->sin_port));
                if (s_roster[i].id != 0) {
                    return s_roster[i].id;
                }
                return (uint32_t)(i + 1);
            }
        }
    }

    return 0;
}

static int ws2_transport_recv(uint32_t *sender_id, void *buf, int buf_size)
{
    SOCKADDR_IN from_addr;
    int from_len;
    int ret;

    if (s_ws2_socket == INVALID_SOCKET || !buf || buf_size <= 0 || !s_ws2_socket_bound) {
        return 0;
    }

    for (;;) {
        from_len = (int)sizeof(from_addr);
        ret = recvfrom(s_ws2_socket, (char *)buf, buf_size, 0,
                       (struct sockaddr *)&from_addr, &from_len);
        if (ret == SOCKET_ERROR) {
            int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK) {
                return 0;
            }
            if (err == WSAECONNRESET && net_ls_reliable()) {
                continue;   /* [round F FA] an old ICMP port-unreachable, not a lost link */
            }
            TD5_LOG_W(NET_LOG, "recvfrom failed: %d", err);
            if (err == WSAECONNRESET) {
                s_connection_lost = 1;
            }
            return 0;
        }

        /* S10: the JOIN handshake rides the GAME socket (so it crosses routers
           via the UPnP-opened port), tagged with WS2_DISCOVERY_MAGIC so it is
           distinguishable from a DXPTYPE (0-12) message BEFORE dispatch. The
           lockstep wire protocol is untouched. Consume it here and keep
           draining the next datagram. */
        if (ret >= 8 && *(const uint32_t *)buf == WS2_DISCOVERY_MAGIC) {
            ws2_handle_game_control(buf, ret, &from_addr);
            continue;
        }

        /* [SEC 2026-06-15] DXPTYPE traffic is wrapped in a per-session token
         * envelope [4B token][message]. Validate + strip it before anything
         * else: an off-path blind spoofer that never saw the JOIN handshake
         * cannot guess the random token, so it can't forge frames even knowing
         * the endpoint addresses. (On-path sniffers can read the token off the
         * wire -- out of scope; that needs per-packet crypto.) The token is not
         * known in the pre-join window (== 0) -> fall back to the address check
         * alone so legitimate early packets aren't dropped. */
        if (ret < (int)(NET_TOKEN_SIZE + 4))
            continue;                       /* too short for a token + a type */
        {
            uint32_t pkt_token;
            memcpy(&pkt_token, buf, NET_TOKEN_SIZE);
            if (s_session_token != 0 && pkt_token != s_session_token) {
                TD5_LOG_W(NET_LOG, "Dropped DXPTYPE with bad session token");
                continue;
            }
            memmove(buf, (uint8_t *)buf + NET_TOKEN_SIZE,
                    (size_t)(ret - NET_TOKEN_SIZE));
            ret -= NET_TOKEN_SIZE;
        }

        /* [SEC 2026-06-15] Source-validate lockstep DXPTYPE traffic before it
         * reaches any handler. The protocol is star-topology + host-mediated,
         * so the ONLY legitimate source is:
         *   - on a client: the host's address;
         *   - on the host: a known, joined peer (resolved id != 0).
         * Dropping anything else stops a spoofed datagram from any other host
         * on the network from injecting frames / DISCONNECT / ROSTER / RESYNC
         * (trivial remote kick / roster-hijack / desync). UDP source addresses
         * are still forgeable off-path -- a per-session token would be the
         * stronger guarantee -- but this closes the unauthenticated LAN/any-host
         * case at one choke point covering every DXPTYPE handler. */
        {
            uint32_t sid = ws2_resolve_sender_id(&from_addr);
            if (s_is_host) {
                if (sid == 0) {
                    TD5_LOG_W(NET_LOG, "Dropped DXPTYPE from unknown source");
                    continue;
                }
            } else if (from_addr.sin_addr.s_addr != s_ws2_host_addr.sin_addr.s_addr ||
                       from_addr.sin_port != s_ws2_host_addr.sin_port) {
                TD5_LOG_W(NET_LOG, "Dropped DXPTYPE from non-host source");
                continue;
            }
            if (sender_id) {
                *sender_id = sid;
            }
            return ret;
        }
    }
}

static const SOCKADDR_IN *ws2_get_target_addr(uint32_t target_id)
{
    int slot;

    if (target_id == 0) {
        return NULL;
    }

    slot = find_slot_by_id(target_id);
    if (slot >= 0 && slot < TD5_NET_MAX_PLAYERS && s_ws2_peer_valid[slot]) {
        return &s_ws2_peer_addrs[slot];
    }

    if (!s_is_host) {
        return &s_ws2_host_addr;
    }

    return NULL;
}

static int ws2_transport_send(uint32_t target_id, const void *data, int size)
{
    const SOCKADDR_IN *target_addr;
    int sent;
    int i;
    uint8_t pkt[NET_MAX_DATAGRAM + NET_TOKEN_SIZE];
    int     pkt_len;

    if (s_ws2_socket == INVALID_SOCKET || !data || size <= 0 || !s_ws2_socket_bound) {
        return 0;
    }

    /* [SEC 2026-06-15] Wrap the message in the per-session token envelope
     * [4B token][message]; ws2_transport_recv validates + strips it. Senders
     * always hold a non-zero token by the time they emit DXPTYPE traffic (host:
     * from session create; client: from JOIN_ACK). */
    if (size > (int)sizeof(pkt) - NET_TOKEN_SIZE) {
        TD5_LOG_W(NET_LOG, "send size %d exceeds token envelope", size);
        return 0;
    }
    memcpy(pkt, &s_session_token, NET_TOKEN_SIZE);
    memcpy(pkt + NET_TOKEN_SIZE, data, (size_t)size);
    pkt_len = size + NET_TOKEN_SIZE;

    if (target_id == 0) {
        if (s_is_host) {
            int sent_any = 0;
            for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
                if (i == s_local_slot || !s_roster[i].active || !s_ws2_peer_valid[i]) {
                    continue;
                }
                /* [round F FA] a slot dropped from the lockstep gets nothing more,
                 * [round G GB] unless it is catching up to rejoin */
                if (((uint32_t)s_ls_dropped & (1u << i)) && s_ls_rj_state[i] < RJ_SYNCING) {
                    continue;
                }
                sent = sendto(s_ws2_socket, (const char *)pkt, pkt_len, 0,
                              (const struct sockaddr *)&s_ws2_peer_addrs[i],
                              (int)sizeof(s_ws2_peer_addrs[i]));
                if (sent == SOCKET_ERROR) {
                    TD5_LOG_W(NET_LOG, "sendto(broadcast slot=%d) failed: %d", i, (int)WSAGetLastError());
                    continue;
                }
                sent_any = 1;
            }
            return sent_any ? 1 : 0;
        }

        target_addr = &s_ws2_host_addr;
    } else {
        target_addr = ws2_get_target_addr(target_id);
    }

    if (!target_addr) {
        return 0;
    }

    sent = sendto(s_ws2_socket, (const char *)pkt, pkt_len, 0,
                  (const struct sockaddr *)target_addr, (int)sizeof(*target_addr));
    if (sent == SOCKET_ERROR) {
        TD5_LOG_W(NET_LOG, "sendto(target=%u) failed: %d", target_id, (int)WSAGetLastError());
        return 0;
    }

    return 1;
}

static void ws2_transport_shutdown(void)
{
    ws2_discovery_shutdown();

    if (s_ws2_socket != INVALID_SOCKET) {
        closesocket(s_ws2_socket);
        s_ws2_socket = INVALID_SOCKET;
    }
    if (s_ws2_event != WSA_INVALID_EVENT) {
        WSACloseEvent(s_ws2_event);
        s_ws2_event = WSA_INVALID_EVENT;
    }
    if (s_ws2_started) {
        WSACleanup();
        s_ws2_started = 0;
    }

    s_evt_receive = NULL;
    s_receive_event_is_ws2 = 0;
    s_ws2_socket_bound = 0;
    memset(&s_ws2_host_addr, 0, sizeof(s_ws2_host_addr));
    memset(s_ws2_peer_addrs, 0, sizeof(s_ws2_peer_addrs));
    memset(s_ws2_peer_valid, 0, sizeof(s_ws2_peer_valid));
    memset(s_ws2_enum_host_addrs, 0, sizeof(s_ws2_enum_host_addrs));
}

/* ========================================================================
 * Discovery Socket + Join Request Handler
 * ======================================================================== */

static int ws2_discovery_init(void)
{
    SOCKADDR_IN bind_addr;
    BOOL opt_broadcast = TRUE;
    BOOL opt_reuse = TRUE;
    u_long nonblocking = 1;

    if (s_ws2_disc_socket != INVALID_SOCKET)
        return 1;

    s_ws2_disc_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_ws2_disc_socket == INVALID_SOCKET) {
        TD5_LOG_E(NET_LOG, "Discovery: socket() failed: %d", (int)WSAGetLastError());
        return 0;
    }

    setsockopt(s_ws2_disc_socket, SOL_SOCKET, SO_BROADCAST,
               (const char *)&opt_broadcast, sizeof(opt_broadcast));
    setsockopt(s_ws2_disc_socket, SOL_SOCKET, SO_REUSEADDR,
               (const char *)&opt_reuse, sizeof(opt_reuse));
    ioctlsocket(s_ws2_disc_socket, FIONBIO, &nonblocking);

    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = net_bind_addr();   /* [round F FA] */
    bind_addr.sin_port = htons(WS2_DISCOVERY_PORT);

    if (bind(s_ws2_disc_socket, (const struct sockaddr *)&bind_addr,
             sizeof(bind_addr)) == SOCKET_ERROR)
    {
        TD5_LOG_W(NET_LOG, "Discovery: bind(%u) failed: %d (non-fatal for clients)",
                  (unsigned)WS2_DISCOVERY_PORT, (int)WSAGetLastError());
    }

    TD5_LOG_I(NET_LOG, "Discovery socket initialized on port %u",
              (unsigned)WS2_DISCOVERY_PORT);
    return 1;
}

static void ws2_discovery_shutdown(void)
{
    if (s_ws2_disc_socket != INVALID_SOCKET) {
        closesocket(s_ws2_disc_socket);
        s_ws2_disc_socket = INVALID_SOCKET;
    }
    if (s_ws2_browse_socket != INVALID_SOCKET) {
        closesocket(s_ws2_browse_socket);
        s_ws2_browse_socket = INVALID_SOCKET;
    }
}

/** Host: tell a joiner we rejected them (session full / wrong password). */
/* ---- [round G GB item 4] mod download: host token table + client hooks ----
 * At most 2 downloaders at a time, each bound to the address:port its JOIN_NAK
 * went to, expiring after 60 s idle. Sends are capped per token by a byte rate
 * (TD5RE_NET_MOD_SHARE_KBPS, default 4096 KB/s) and a total (the offer's bytes
 * x 1.5 + 4 MB, retries included), so a token cannot be used to flood anyone. */
typedef struct {
    SOCKADDR_IN addr;
    uint32_t    token;
    uint32_t    last_ms;
    uint64_t    sent, cap;
    double      bucket;
    uint32_t    bucket_ms;
} MsToken;
static MsToken       s_ms_tok[2];
static volatile LONG s_ms_cl_token;          /* client: token from the last JOIN_NAK(MODS) */

static int net_mod_share_on(void)
{
    return td5_env_int("TD5RE_NET_MOD_SHARE", 1, 0, 1);
}
static int net_mod_share_kbps(void)
{
    return td5_env_int("TD5RE_NET_MOD_SHARE_KBPS", 4096, 64, 1048576);
}

/* Host: a token for this refused player, 0 when sharing is off / impossible. */
static uint32_t ms_host_token_for(const SOCKADDR_IN *a)
{
    uint32_t now = ls_now(), len = 0;
    uint64_t total = 0;
    char why[160];
    int i, pick = -1;
    if (!net_mod_share_on() || s_active) return 0;
    if (!td5_modshare_host_offer(&len, &total, why, sizeof why)) {
        TD5_LOG_W(NET_LOG, "mods share: nothing to offer (%s)", why);
        return 0;
    }
    for (i = 0; i < 2; i++)
        if (s_ms_tok[i].token && s_ms_tok[i].addr.sin_addr.s_addr == a->sin_addr.s_addr &&
            s_ms_tok[i].addr.sin_port == a->sin_port) pick = i;
    for (i = 0; i < 2 && pick < 0; i++)
        if (!s_ms_tok[i].token || ls_since(now, s_ms_tok[i].last_ms) > 60000u) pick = i;
    if (pick < 0) { TD5_LOG_W(NET_LOG, "mods share: two downloads already running"); return 0; }
    memset(&s_ms_tok[pick], 0, sizeof s_ms_tok[pick]);
    s_ms_tok[pick].addr = *a;
    s_ms_tok[pick].token = (ls_now() * 2654435761u) ^ (uint32_t)GetCurrentProcessId() ^ ((uint32_t)a->sin_port << 16) ^ 0x6D6F6421u;
    if (!s_ms_tok[pick].token) s_ms_tok[pick].token = 1;
    s_ms_tok[pick].last_ms = now;
    s_ms_tok[pick].cap = total + total / 2 + (uint64_t)len * 2 + 4u * 1024u * 1024u;
    s_ms_tok[pick].bucket = 64.0 * 1024.0;
    s_ms_tok[pick].bucket_ms = now;
    TD5_LOG_I(NET_LOG, "mods share: download token for %s:%u (%llu bytes of mods, list %u bytes)",
              inet_ntoa(a->sin_addr), (unsigned)ntohs(a->sin_port), (unsigned long long)total, (unsigned)len);
    return s_ms_tok[pick].token;
}

/* Host: the token record for a request, or NULL (wrong token / address / expired). */
static MsToken *ms_host_tok(uint32_t token, const SOCKADDR_IN *a)
{
    int i;
    uint32_t now = ls_now();
    for (i = 0; i < 2; i++) {
        MsToken *t = &s_ms_tok[i];
        if (!t->token || t->token != token) continue;
        if (t->addr.sin_addr.s_addr != a->sin_addr.s_addr || t->addr.sin_port != a->sin_port) return NULL;
        if (ls_since(now, t->last_ms) > 60000u) { t->token = 0; return NULL; }
        {   /* refill the byte bucket */
            double add = (double)ls_since(now, t->bucket_ms) * (double)net_mod_share_kbps() * 1.024;
            t->bucket += add;
            if (t->bucket > 256.0 * 1024.0) t->bucket = 256.0 * 1024.0;
            t->bucket_ms = now;
        }
        t->last_ms = now;
        return t;
    }
    return NULL;
}

/* Host: send one datagram of a download if the token's rate and total allow it. */
static int ms_host_send(MsToken *t, const void *buf, int len)
{
    if (t->sent + (uint64_t)len > t->cap) {
        TD5_LOG_W(NET_LOG, "mods share: token %08X reached its byte cap", (unsigned)t->token);
        t->token = 0;
        return 0;
    }
    if (t->bucket < (double)len) return 0;          /* over the rate: the client asks again */
    t->bucket -= (double)len;
    t->sent += (uint64_t)len;
    sendto(s_ws2_socket, (const char *)buf, len, 0, (const struct sockaddr *)&t->addr, (int)sizeof(t->addr));
    return 1;
}

static void ms_host_handle(uint32_t type, const uint32_t *w, int size, const SOCKADDR_IN *from)
{
    MsToken *t;
    uint32_t pkt[(16 + TD5_MODSHARE_CHUNK) / 4 + 4];
    if (!s_is_host || s_active || size < 20) return;     /* lobby only */
    t = ms_host_tok(w[2], from);
    if (!t) return;
    if (type == WS2_DISC_MOD_LIST_REQ) {
        uint32_t len = 0, npages, p, cnt = w[4] > 32 ? 32 : w[4];
        uint64_t total = 0;
        const uint8_t *offer = td5_modshare_host_offer(&len, &total, NULL, 0);
        if (!offer) return;
        npages = (len + TD5_MODSHARE_PAGE - 1) / TD5_MODSHARE_PAGE;
        for (p = w[3]; p < npages && p < w[3] + cnt; p++) {
            uint32_t off = p * TD5_MODSHARE_PAGE;
            uint32_t n = (off + TD5_MODSHARE_PAGE <= len) ? TD5_MODSHARE_PAGE : len - off;
            pkt[0] = WS2_DISCOVERY_MAGIC; pkt[1] = WS2_DISC_MOD_LIST; pkt[2] = t->token;
            pkt[3] = p; pkt[4] = npages; pkt[5] = len; pkt[6] = n;
            memcpy(&pkt[7], offer + off, n);
            if (!ms_host_send(t, pkt, (int)(28 + n))) break;
        }
    } else if (type == WS2_DISC_MOD_RANGE_REQ && size >= 28) {
        static uint8_t range[TD5_MODSHARE_RANGE * TD5_MODSHARE_CHUNK];
        uint32_t cnt = w[6] > TD5_MODSHARE_RANGE ? TD5_MODSHARE_RANGE : w[6], c;
        int got;
        if (w[5] % TD5_MODSHARE_CHUNK) return;
        got = td5_modshare_host_read(w[3], w[4], w[5], range, (int)(cnt * TD5_MODSHARE_CHUNK));
        for (c = 0; got > 0 && c * TD5_MODSHARE_CHUNK < (uint32_t)got; c++) {
            uint32_t off = c * TD5_MODSHARE_CHUNK;
            uint32_t n = ((uint32_t)got - off > TD5_MODSHARE_CHUNK) ? TD5_MODSHARE_CHUNK : (uint32_t)got - off;
            pkt[0] = WS2_DISCOVERY_MAGIC; pkt[1] = WS2_DISC_MOD_CHUNK; pkt[2] = t->token;
            pkt[3] = w[3]; pkt[4] = w[4]; pkt[5] = w[5] + off; pkt[6] = n;
            memcpy(&pkt[7], range + off, n);
            if (!ms_host_send(t, pkt, (int)(28 + n))) break;
        }
    }
}

/* Client: the module's requests, sent to the host it dialled. */
static int ms_client_send(const void *msg, int len)
{
    uint32_t w[8];
    if (len < 8 || len > (int)sizeof(w) || s_ws2_socket == INVALID_SOCKET) return 0;
    memcpy(w, msg, (size_t)len);
    w[0] = WS2_DISCOVERY_MAGIC;
    w[1] = (w[1] == TD5_MODSHARE_REQ_LIST) ? WS2_DISC_MOD_LIST_REQ : WS2_DISC_MOD_RANGE_REQ;
    return sendto(s_ws2_socket, (const char *)w, len, 0, (const struct sockaddr *)&s_ws2_host_addr,
                  (int)sizeof(s_ws2_host_addr)) == len;
}

uint32_t td5_net_mods_download_token(void) { return (uint32_t)s_ms_cl_token; }
void td5_net_mods_pump(void) { td5_modshare_client_pump(ms_client_send, td5_plat_time_ms()); }
int td5_net_rejoin_same_host(void)
{
    if (!s_initialized || s_is_host) return 0;
    InterlockedExchange(&s_ms_cl_token, 0);
    net_begin_client_join(s_local_player_name);
    TD5_LOG_I(NET_LOG, "Join again (same host) as \"%s\"", s_local_player_name);
    return 1;
}

static void ws2_send_join_nak(const SOCKADDR_IN *from_addr, int reason)
{
    DiscoveryMsg nak;
    if (!from_addr || s_ws2_socket == INVALID_SOCKET) return;
    memset(&nak, 0, sizeof(nak));
    nak.magic = WS2_DISCOVERY_MAGIC;
    nak.disc_type = WS2_DISC_JOIN_NAK;
    nak.nak_reason = (uint32_t)reason;
    nak.proto_version = (uint32_t)TD5_NET_PROTO_VERSION;
    sendto(s_ws2_socket, (const char *)&nak, sizeof(nak), 0,
           (const struct sockaddr *)from_addr, (int)sizeof(*from_addr));
}

/**
 * Host-side: accept (or re-ACK) a join from `from_addr`, sending JOIN_ACK back
 * over `reply_socket`. Enforces the join password + the max-players limit
 * (JOIN_NAK on rejection). Idempotent so a retried JOIN_REQ is harmless.
 */
static void ws2_accept_join(const SOCKADDR_IN *from_addr, const char *name,
                            const char *password, SOCKET reply_socket,
                            uint32_t peer_proto_version, uint32_t peer_knob_hash,
                            uint64_t peer_mods_hash)
{
    int slot = -1, active_count = 0;
    int i;
    DiscoveryMsg ack;

    if (!s_is_host || !from_addr)
        return;

    /* [round F FA] Same build but different sim-affecting TD5RE_* knobs: the
     * two machines would run different simulations from the first tick. The
     * version gate below runs first, so a v1/v2 peer still gets VERSION. */
    if (peer_proto_version == (uint32_t)TD5_NET_PROTO_VERSION &&
        peer_knob_hash != s_sim_knob_hash) {
        TD5_LOG_W(NET_LOG, "Join rejected: sim knob hash 0x%08X, ours 0x%08X "
                  "(the TD5RE_ knob lists are in each side's net log)",
                  (unsigned)peer_knob_hash, (unsigned)s_sim_knob_hash);
        ws2_send_join_nak(from_addr, WS2_NAK_KNOBS);
        return;
    }
    /* [round F FA] Race-affecting mods (car tuning, tracks, any non-cosmetic
     * file) must match too; a cosmetic-only difference hashes to the same value.
     * The refusal carries the host's mod list so the player knows what to get. */
    if (peer_proto_version == (uint32_t)TD5_NET_PROTO_VERSION &&
        peer_mods_hash != td5_mods_sim_hash()) {
        DiscoveryMsg nak;
        char summary[160];
        if (!td5_mods_sim_summary(summary, sizeof summary)) summary[0] = 0;
        TD5_LOG_W(NET_LOG, "Join rejected: mods hash %016llX, ours %016llX (ours: %s)",
                  (unsigned long long)peer_mods_hash, (unsigned long long)td5_mods_sim_hash(),
                  summary[0] ? summary : "no race-affecting mod");
        memset(&nak, 0, sizeof(nak));
        nak.magic = WS2_DISCOVERY_MAGIC;
        nak.disc_type = WS2_DISC_JOIN_NAK;
        nak.nak_reason = WS2_NAK_MODS;
        nak.proto_version = (uint32_t)TD5_NET_PROTO_VERSION;
        snprintf(nak.session_name, sizeof nak.session_name, "%s",
                 summary[0] ? summary : "NONE");
        nak.session_token = ms_host_token_for(from_addr);   /* [round G GB item 4] 0 = no download */
        if (s_ws2_socket != INVALID_SOCKET)
            sendto(s_ws2_socket, (const char *)&nak, sizeof(nak), 0,
                   (const struct sockaddr *)from_addr, (int)sizeof(*from_addr));
        return;
    }

    /* [NET PROTO PHASE 0] Version gate FIRST -- before the password and
     * capacity gates. A peer on a different protocol cannot be allowed into
     * the roster at all: lockstep has no state correction, so it would run a
     * different sim and the failure would surface mid-race as unexplainable
     * physics rather than as a join error. */
    if (peer_proto_version != (uint32_t)TD5_NET_PROTO_VERSION) {
        TD5_LOG_W(NET_LOG, "Join rejected: protocol v%u, we speak v%d",
                  (unsigned)peer_proto_version, TD5_NET_PROTO_VERSION);
        ws2_send_join_nak(from_addr, WS2_NAK_VERSION);
        return;
    }

    /* [round G GB item 1] A race runs: a player the host dropped may come back
     * under the same nickname and take their car back (see ls_rejoin_slot_for). */
    if (s_active && net_ls_reliable()) {
        int why = 0;
        int rs = ls_rejoin_slot_for(name, &why);
        if (rs < 0 && why) {
            DiscoveryMsg nak;
            TD5_LOG_W(NET_LOG, "Rejoin refused for \"%s\": reason %d", name ? name : "", why);
            memset(&nak, 0, sizeof(nak));
            nak.magic = WS2_DISCOVERY_MAGIC;
            nak.disc_type = WS2_DISC_JOIN_NAK;
            nak.nak_reason = WS2_NAK_REJOIN;
            nak.player_count = (uint32_t)why;
            nak.proto_version = (uint32_t)TD5_NET_PROTO_VERSION;
            sendto(s_ws2_socket, (const char *)&nak, sizeof(nak), 0,
                   (const struct sockaddr *)from_addr, (int)sizeof(*from_addr));
            return;
        }
        if (rs > 0 && s_host_password[0] &&
            (!password || strncmp(password, s_host_password, sizeof(s_host_password)) != 0)) {
            TD5_LOG_W(NET_LOG, "Rejoin refused: wrong password");
            ws2_send_join_nak(from_addr, WS2_NAK_PASSWORD);
            return;
        }
        if (rs > 0) {
            int same = s_ws2_peer_valid[rs] &&
                       s_ws2_peer_addrs[rs].sin_addr.s_addr == from_addr->sin_addr.s_addr &&
                       s_ws2_peer_addrs[rs].sin_port == from_addr->sin_port;
            if (!same || s_ls_rj_state[rs] == RJ_NONE) {
                s_ws2_peer_addrs[rs] = *from_addr;
                s_ws2_peer_valid[rs] = 1;
                InterlockedExchange(&s_ls_heard_ms[rs], (LONG)ls_now());
                InterlockedExchange(&s_ls_rj_ready[rs], 0);
                InterlockedExchange(&s_ls_rj_state[rs], RJ_STARTING);
                s_ls_rj_start_ms[rs] = 0;          /* the worker sends the race start now */
                s_ls_rj_start_resends[rs] = 0;
                s_ls_rj_accept_ms[rs] = ls_now();
                s_ls_rj_accept_round[rs] = s_sync_sequence;
                TD5_LOG_I(NET_LOG, "Rejoin accepted: slot %d \"%s\" at round %u (it replays the race)",
                          rs, s_roster[rs].name, (unsigned)s_sync_sequence);
            }
            memset(&ack, 0, sizeof(ack));
            ack.magic = WS2_DISCOVERY_MAGIC;
            ack.disc_type = WS2_DISC_JOIN_ACK;
            ack.assigned_slot = (uint32_t)rs;
            ack.assigned_id   = s_roster[rs].id;
            ack.game_port     = (uint16_t)s_game_port;
            ack.session_token = s_session_token;
            ack.proto_version = (uint32_t)TD5_NET_PROTO_VERSION;
            ack.game_type     = WS2_ACK_REJOIN;
            memcpy(ack.session_name, s_session.name, sizeof(ack.session_name) - 1);   /* ack is zeroed */
            if (reply_socket != INVALID_SOCKET)
                sendto(reply_socket, (const char *)&ack, sizeof(ack), 0,
                       (const struct sockaddr *)from_addr, (int)sizeof(*from_addr));
            return;
        }
    }

    if (s_session.sealed) {
        ws2_send_join_nak(from_addr, WS2_NAK_FULL);
        return;
    }

    /* Already-known peer (a retried JOIN_REQ)? Re-use its slot, just re-ACK. */
    for (i = 1; i < TD5_NET_MAX_PLAYERS; i++) {
        if (s_ws2_peer_valid[i] && s_roster[i].active &&
            s_ws2_peer_addrs[i].sin_addr.s_addr == from_addr->sin_addr.s_addr &&
            s_ws2_peer_addrs[i].sin_port == from_addr->sin_port) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        /* New joiner: password gate, then capacity gate. */
        if (s_host_password[0] &&
            (!password || strncmp(password, s_host_password, sizeof(s_host_password)) != 0)) {
            TD5_LOG_W(NET_LOG, "Join rejected: wrong password");
            ws2_send_join_nak(from_addr, WS2_NAK_PASSWORD);
            return;
        }
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
            if (s_roster[i].active) active_count++;
        if (active_count >= (int)s_session.max_players) {
            TD5_LOG_W(NET_LOG, "Join rejected: session full (%d/%u)",
                      active_count, s_session.max_players);
            ws2_send_join_nak(from_addr, WS2_NAK_FULL);
            return;
        }
        for (i = 1; i < TD5_NET_MAX_PLAYERS; i++) {
            if (!s_roster[i].active) { slot = i; break; }
        }
    }

    if (slot < 0) {
        ws2_send_join_nak(from_addr, WS2_NAK_FULL);
        return;
    }

    if (!s_roster[slot].active) {
        s_roster[slot].id = (uint32_t)(slot + 1);
        s_roster[slot].active = 1;
        if (name && name[0])
            snprintf(s_roster[slot].name, sizeof(s_roster[slot].name), "%s", name);
        else
            snprintf(s_roster[slot].name, sizeof(s_roster[slot].name), "Player %d", slot + 1);
        s_slot_latency[slot] = 0;
        s_slot_rtt_n[slot] = 0;   /* [round G GB] fresh RTT history for the delay pick */
        s_player_count++;
        InterlockedIncrement(&s_sync_generation);
        TD5_LOG_I(NET_LOG, "Join accepted: slot=%d id=%u name=\"%s\"",
                  slot, s_roster[slot].id, s_roster[slot].name);
    }

    s_ws2_peer_addrs[slot] = *from_addr;
    s_ws2_peer_valid[slot] = 1;

    memset(&ack, 0, sizeof(ack));
    ack.magic = WS2_DISCOVERY_MAGIC;
    ack.disc_type = WS2_DISC_JOIN_ACK;
    ack.assigned_slot = (uint32_t)slot;
    ack.assigned_id   = s_roster[slot].id;
    ack.game_port     = (uint16_t)s_game_port;
    ack.session_token = s_session_token;   /* [SEC] only sent after the pw gate */
    ack.proto_version = (uint32_t)TD5_NET_PROTO_VERSION;
    strncpy(ack.session_name, s_session.name, sizeof(ack.session_name) - 1);

    if (reply_socket != INVALID_SOCKET) {
        sendto(reply_socket, (const char *)&ack, sizeof(ack), 0,
               (const struct sockaddr *)from_addr, (int)sizeof(*from_addr));
    }

    broadcast_roster();
    ws2_broadcast_roster_info();
}

/** Legacy discovery-socket join entry; delegates to the shared accept path. */
static void ws2_handle_join_request(const SOCKADDR_IN *from_addr,
                                    uint32_t peer_proto_version,
                                    uint32_t peer_knob_hash)
{
    ws2_accept_join(from_addr, NULL, NULL, s_ws2_disc_socket, peer_proto_version,
                    peer_knob_hash, 0u);   /* legacy discovery path: no v4 client uses it */
}

/** Host: broadcast per-slot names + latency so clients can render the roster. */
static void ws2_broadcast_roster_info(void)
{
    RosterInfoMsg info;
    int i;
    if (!s_is_host || s_ws2_socket == INVALID_SOCKET) return;
    memset(&info, 0, sizeof(info));
    info.magic = WS2_DISCOVERY_MAGIC;
    info.disc_type = WS2_DISC_ROSTER_INFO;
    info.host_slot = (uint32_t)s_local_slot;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        info.active[i] = s_roster[i].active ? 1u : 0u;
        info.latency_ms[i] = (s_slot_latency[i] >= 0) ? (uint32_t)s_slot_latency[i] : 0u;
        snprintf(info.names[i], sizeof(info.names[i]), "%s", s_roster[i].name);
        info.td6_color[i] = s_slot_td6_color[i];
    }
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        if (i == s_local_slot || !s_roster[i].active || !s_ws2_peer_valid[i]) continue;
        sendto(s_ws2_socket, (const char *)&info, sizeof(info), 0,
               (const struct sockaddr *)&s_ws2_peer_addrs[i],
               (int)sizeof(s_ws2_peer_addrs[i]));
    }
}

/** Host: send an RTT PING (token = now) to each active client. */
static void ws2_send_pings(void)
{
    PingMsg ping;
    int i;
    if (!s_is_host || s_ws2_socket == INVALID_SOCKET) return;
    memset(&ping, 0, sizeof(ping));
    ping.magic = WS2_DISCOVERY_MAGIC;
    ping.disc_type = WS2_DISC_PING;
    ping.token = td5_plat_time_ms();
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        if (i == s_local_slot || !s_roster[i].active || !s_ws2_peer_valid[i]) continue;
        sendto(s_ws2_socket, (const char *)&ping, sizeof(ping), 0,
               (const struct sockaddr *)&s_ws2_peer_addrs[i],
               (int)sizeof(s_ws2_peer_addrs[i]));
    }
}

/**
 * Dispatch a magic-tagged control datagram received on the GAME socket: the
 * JOIN handshake (REQ/ACK/NAK) plus the lobby PING/PONG + ROSTER_INFO channel.
 */
/* [round X item 6 2026-12-01] Source check for host-originated control traffic
 * on a client. s_ws2_host_addr is the address the client DIALLED (the LAN
 * session it picked: discovered IP + announced game port, or the direct-join
 * IP:port) and it is set before the first JOIN_REQ goes out. The host answers
 * from its game socket, the same socket the JOIN_REQ reached, so a genuine
 * JOIN_ACK / JOIN_NAK / PING / ROSTER_INFO always arrives from exactly that
 * IP:port: on the LAN, through loopback, and through a UPnP or manual port
 * forward (the NAT rewrites the reply back to the forwarded external IP:port
 * the client dialled; a hairpin NAT that did not rewrite the source would
 * break every TCP/UDP reply, not just ours). Anything else is a spoofer and
 * is dropped. Returns 1 when the datagram came from the host. */
static int ws2_from_host(const SOCKADDR_IN *from_addr)
{
    return from_addr &&
           from_addr->sin_addr.s_addr == s_ws2_host_addr.sin_addr.s_addr &&
           from_addr->sin_port == s_ws2_host_addr.sin_port;
}

static void ws2_log_dropped_control(uint32_t type, const SOCKADDR_IN *from_addr, const char *why)
{
    static unsigned s_dropped;
    char from_ip[32], host_ip[32];
    if (++s_dropped > 32) return;   /* bounded: a flood must not flood the log */
    snprintf(from_ip, sizeof from_ip, "%s", inet_ntoa(from_addr->sin_addr));
    snprintf(host_ip, sizeof host_ip, "%s", inet_ntoa(s_ws2_host_addr.sin_addr));
    TD5_LOG_W(NET_LOG, "Dropped control type %u from %s:%u (%s; host %s:%u)%s",
              (unsigned)type, from_ip, (unsigned)ntohs(from_addr->sin_port), why,
              host_ip, (unsigned)ntohs(s_ws2_host_addr.sin_port),
              s_dropped == 32 ? " -- further drops not logged" : "");
}

static void ws2_handle_game_control(const void *buf, int size, const SOCKADDR_IN *from_addr)
{
    uint32_t type;
    if (!buf || !from_addr || size < 8)
        return;
    type = ((const uint32_t *)buf)[1];   /* disc_type follows the magic */

    /* [round X item 6] A client converses only with the host it dialled: the
     * host-originated types are accepted from that address alone. */
    if (!s_is_host &&
        (type == WS2_DISC_JOIN_ACK || type == WS2_DISC_JOIN_NAK ||
         type == WS2_DISC_PING || type == WS2_DISC_ROSTER_INFO ||
         type == WS2_DISC_MOD_LIST || type == WS2_DISC_MOD_CHUNK) &&
        !ws2_from_host(from_addr)) {
        ws2_log_dropped_control(type, from_addr, "not the dialled host");
        return;
    }
    /* [round X item 6] Host: a CAR_INFO must come from the joined peer that
     * owns the slot it names (it used to let any sender set any slot's car). */
    if (s_is_host && type == WS2_DISC_CAR_INFO && size >= WS2_CARINFO_MSG_V0_SIZE) {
        const CarInfoMsg *cm = (const CarInfoMsg *)buf;
        int sender_slot = find_slot_by_id(ws2_resolve_sender_id(from_addr));
        if (sender_slot < 0 || sender_slot == s_local_slot || (uint32_t)sender_slot != cm->slot) {
            ws2_log_dropped_control(type, from_addr, "CAR_INFO not from the slot's peer");
            return;
        }
    }

    switch (type) {
    case WS2_DISC_MOD_LIST_REQ:     /* [round G GB item 4] host: serve a refused player */
    case WS2_DISC_MOD_RANGE_REQ:
        ms_host_handle(type, (const uint32_t *)buf, size, from_addr);
        break;
    case WS2_DISC_MOD_LIST:         /* [round G GB item 4] client: the host's offer */
        if (!s_is_host && size >= 28) {
            const uint32_t *w = (const uint32_t *)buf;
            if (w[2] == td5_modshare_client_token() && w[6] <= TD5_MODSHARE_PAGE && size >= (int)(28 + w[6]))
                td5_modshare_client_on_list(w[3], w[4], w[5], (const uint8_t *)buf + 28, (int)w[6]);
        }
        break;
    case WS2_DISC_MOD_CHUNK:
        if (!s_is_host && size >= 28) {
            const uint32_t *w = (const uint32_t *)buf;
            if (w[2] == td5_modshare_client_token() && w[6] <= TD5_MODSHARE_CHUNK && size >= (int)(28 + w[6]))
                td5_modshare_client_on_chunk(w[3], w[4], w[5], (const uint8_t *)buf + 28, (int)w[6]);
        }
        break;
    case WS2_DISC_JOIN_REQ:
        /* Host: a client wants in (player name + password in the payload). */
        /* [NET PROTO PHASE 0] Accept the shorter v0 packet too, so a
         * pre-versioning peer gets an explicit JOIN_NAK(VERSION) rather than
         * being silently dropped by the size check. */
        if (s_is_host && size >= WS2_DISCOVERY_MSG_V0_SIZE) {
            const DiscoveryMsg *dm = (const DiscoveryMsg *)buf;
            char name[64], pw[32];
            uint32_t ver = (size >= WS2_DISCOVERY_MSG_VER_SIZE) ? dm->proto_version : 0u;
            uint32_t kh  = (size >= (int)offsetof(DiscoveryMsg, mods_hash)) ? dm->sim_knob_hash : 0u;
            uint64_t mh  = (size >= (int)sizeof(DiscoveryMsg)) ? dm->mods_hash : 0u;
            strncpy(name, dm->session_name, sizeof(name) - 1); name[sizeof(name) - 1] = '\0';
            strncpy(pw, dm->password, sizeof(pw) - 1);         pw[sizeof(pw) - 1] = '\0';
            ws2_accept_join(from_addr, name, pw, s_ws2_socket, ver, kh, mh);
        }
        break;

    case WS2_DISC_JOIN_ACK:
        /* Client: the host assigned our slot/id and we now know its game addr. */
        if (!s_is_host && size >= (int)sizeof(DiscoveryMsg)) {
            const DiscoveryMsg *dm = (const DiscoveryMsg *)buf;
            int slot = (int)dm->assigned_slot;
            if (slot >= 0 && slot < TD5_NET_MAX_PLAYERS) {
                s_join_nak_reason = 0;
                s_local_slot = slot;
                /* [round G GB item 1] joining a running race: replay it first */
                InterlockedExchange(&s_cl_rj, dm->game_type == WS2_ACK_REJOIN ? 1 : 0);
                if (s_cl_rj)
                    TD5_LOG_I(NET_LOG, "JOIN_ACK: REJOIN of a running race as slot %d", slot);
                s_session_token = dm->session_token;   /* [SEC] adopt the session token */
                s_roster[slot].id = dm->assigned_id ? dm->assigned_id : (uint32_t)(slot + 1);
                s_roster[slot].active = 1;
                if (!s_roster[0].active) { s_roster[0].id = 1; s_roster[0].active = 1; }
                /* [round X item 6] from_addr == s_ws2_host_addr here (checked
                 * above), so the host address is no longer adopted from the
                 * packet: it stays the one the client dialled. */
                s_ws2_peer_addrs[0] = s_ws2_host_addr;
                s_ws2_peer_valid[0] = 1;
                TD5_LOG_I(NET_LOG, "JOIN_ACK: slot %d id %u (host %s:%u)",
                          slot, s_roster[slot].id, inet_ntoa(from_addr->sin_addr),
                          (unsigned)ntohs(from_addr->sin_port));
            }
        }
        break;

    case WS2_DISC_JOIN_NAK:
        /* Client: rejected (wrong password / full). The UI re-prompts/back-offs. */
        if (!s_is_host && size >= WS2_DISCOVERY_MSG_V0_SIZE) {
            const DiscoveryMsg *dm = (const DiscoveryMsg *)buf;
            s_join_nak_reason = (int)dm->nak_reason;
            if (s_join_nak_reason == WS2_NAK_MODS && size >= (int)offsetof(DiscoveryMsg, proto_version))
                InterlockedExchange(&s_ms_cl_token, (LONG)dm->session_token);   /* [round G GB item 4] */
            if (s_join_nak_reason == WS2_NAK_REJOIN)   /* [round G GB] why the rejoin was refused */
                InterlockedExchange(&s_rj_refusal, (LONG)(dm->player_count ? dm->player_count : 1u));
            /* [round F FA] MODS refusal: the host's mod list rides in session_name */
            snprintf(s_join_nak_detail, sizeof s_join_nak_detail, "%.*s",
                     (int)sizeof(dm->session_name) - 1,
                     (s_join_nak_reason == WS2_NAK_MODS) ? dm->session_name : "");
            s_join_pending = 0;
            TD5_LOG_W(NET_LOG, "JOIN_NAK: reason=%d (host proto v%u, ours v%d)",
                      s_join_nak_reason,
                      (size >= WS2_DISCOVERY_MSG_VER_SIZE) ? (unsigned)dm->proto_version : 0u,
                      TD5_NET_PROTO_VERSION);
        }
        break;

    case WS2_DISC_PING:
        /* Client: echo the host's RTT probe back as PONG (same token). */
        if (size >= (int)sizeof(PingMsg)) {
            PingMsg pong = *(const PingMsg *)buf;
            pong.disc_type = WS2_DISC_PONG;
            sendto(s_ws2_socket, (const char *)&pong, sizeof(pong), 0,
                   (const struct sockaddr *)from_addr, (int)sizeof(*from_addr));
        }
        break;

    case WS2_DISC_CAR_INFO:
        /* S31: a client announced its car/paint pick. Host-only. Accept the v0
         * body (through td6_color) and default the secondary-paint fields, so a
         * short packet still records the primary colour. */
        if (s_is_host && size >= WS2_CARINFO_MSG_V0_SIZE) {
            const CarInfoMsg *cm = (const CarInfoMsg *)buf;
            int has_secondary = (size >= (int)sizeof(CarInfoMsg));
            if (cm->slot < TD5_NET_MAX_PLAYERS) {
                s_slot_car[cm->slot]        = cm->car;
                s_slot_paint[cm->slot]      = cm->paint;
                s_slot_td6_color[cm->slot]  = cm->td6_color;
                s_slot_td6_color2[cm->slot] = has_secondary ? cm->td6_color2  : -1;
                s_slot_td6_pattern[cm->slot]= has_secondary ? cm->td6_pattern :  0;
                TD5_LOG_I(NET_LOG,
                          "CAR_INFO: slot %u car=%d paint=%d color=%06X color2=%06X pat=%d",
                          cm->slot, cm->car, cm->paint, (unsigned)cm->td6_color,
                          (unsigned)s_slot_td6_color2[cm->slot],
                          s_slot_td6_pattern[cm->slot]);
            }
        }
        break;

    case WS2_DISC_PONG:
        /* Host: RTT = now - token for the slot this address belongs to. */
        if (s_is_host && size >= (int)sizeof(PingMsg)) {
            const PingMsg *pm = (const PingMsg *)buf;
            int slot = find_slot_by_id(ws2_resolve_sender_id(from_addr));
            if (slot >= 0 && slot < TD5_NET_MAX_PLAYERS) {
                uint32_t rtt = td5_plat_time_ms() - pm->token;
                s_slot_latency[slot] = (rtt > 5000) ? 5000 : (int)rtt;
                /* [round G GB item 3] the last 4 samples, for the input delay pick */
                s_slot_rtt_hist[slot][s_slot_rtt_n[slot]++ & 3] = s_slot_latency[slot];
            }
        }
        break;

    case WS2_DISC_ROSTER_INFO:
        /* Client: adopt the host's per-slot names + latency for the lobby UI. */
        if (!s_is_host && size >= (int)sizeof(RosterInfoMsg)) {
            const RosterInfoMsg *ri = (const RosterInfoMsg *)buf;
            int i;
            /* [round F FA] names + latency only once the race roster is set */
            int roster_frozen = net_ls_reliable() && (s_active || s_ls_cl_start_acked);
            for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
                if (!roster_frozen)
                    s_roster[i].active = ri->active[i] ? 1 : 0;
                s_slot_latency[i] = (int)ri->latency_ms[i];
                /* [SEC 2026-06-15] Bound the read: ri->names[i] is wire data
                 * and may not be NUL-terminated within its 32 bytes; a bare
                 * "%s" would over-read past the field/struct/stack recv buffer.
                 * The precision caps the source scan at the field width. */
                snprintf(s_slot_name[i], sizeof(s_slot_name[i]), "%.*s",
                         (int)sizeof(ri->names[i]) - 1, ri->names[i]);
                snprintf(s_roster[i].name, sizeof(s_roster[i].name), "%.*s",
                         (int)sizeof(ri->names[i]) - 1, ri->names[i]);
                if (i != s_local_slot)   /* [round F FA] remote colours for the lobby */
                    s_slot_td6_color[i] = ri->td6_color[i];
            }
        }
        break;

    default:
        break;
    }

    /* [ITEM 1 2026-06-19] Refresh the client's host-alive clock on any host
     * keepalive control datagram. The lobby keepalive arrives as magic-tagged
     * PING / ROSTER_INFO (1 Hz) plus the JOIN_ACK -- all dispatched here and
     * NEVER through the DXPTYPE worker drain that stamps s_client_last_host_ms
     * (see handle_app_message). Without this the clock was armed once at join
     * and never refreshed, so the lobby watchdog measured silence against a
     * stale stamp and kicked the client to the main menu after ~6 s. Host-
     * originated types only; a client only converses with its host here. */
    if (s_is_client && !s_is_host &&
        (type == WS2_DISC_PING || type == WS2_DISC_ROSTER_INFO ||
         type == WS2_DISC_JOIN_ACK)) {
        uint32_t now = td5_plat_time_ms();
        s_client_last_host_ms = now ? now : 1;
    }
}

/** Client-side: send a magic JOIN_REQ (player name + password) to the host. */
static int ws2_send_join_request(const char *player_name)
{
    DiscoveryMsg req;

    if (s_ws2_socket == INVALID_SOCKET || !s_ws2_socket_bound)
        return 0;

    memset(&req, 0, sizeof(req));
    req.magic = WS2_DISCOVERY_MAGIC;
    req.disc_type = WS2_DISC_JOIN_REQ;
    req.proto_version = (uint32_t)TD5_NET_PROTO_VERSION;
    req.sim_knob_hash = s_sim_knob_hash;   /* [round F FA] */
    req.mods_hash = td5_mods_sim_hash();   /* [round F FA, v4] */
    if (player_name && player_name[0])
        strncpy(req.session_name, player_name, sizeof(req.session_name) - 1);
    strncpy(req.password, s_join_password, sizeof(req.password) - 1);

    return sendto(s_ws2_socket, (const char *)&req, sizeof(req), 0,
                  (const struct sockaddr *)&s_ws2_host_addr,
                  (int)sizeof(s_ws2_host_addr)) != SOCKET_ERROR;
}

/* ========================================================================
 * Resync Barrier Implementation
 *
 * Generation-counted 3-phase: request -> reply -> ack
 * Each topology event increments s_sync_generation.
 * Each completed barrier cycle decrements it by 1.
 * The barrier loops until s_sync_generation reaches 0.
 * ======================================================================== */

/**
 * Host-side resync barrier.
 * Called from HandlePadHost when s_sync_generation >= 2.
 *
 * Flow:
 *   1. ResetEvent(SyncEvent)
 *   2. Send DXPRESYNCREQ (type 10) to each active client
 *   3. Wait on SyncEvent (20s timeout) for all clients to respond
 *   4. On success: decrement s_sync_generation, loop if still > 0
 *   5. Reset sync sequence to 0 after barrier completes
 *
 * Returns 1 on success, 0 on timeout/failure.
 */
static int run_resync_barrier_host(void)
{
    while (InterlockedCompareExchange(&s_sync_generation, 0, 0) != 0) {
        DWORD wait_result;
        int i;
        uint32_t req_buf[1] = { TD5_DXPRESYNCREQ };

        TD5_LOG_I(NET_LOG, "Host resync barrier: generation=%ld",
                  (long)s_sync_generation);

        /* 1. Reset sync event */
        ResetEvent(s_evt_sync);

        /* 2. Send DXPRESYNCREQ to each active remote player */
        s_pending_ack_count = 0;
        s_expected_ack_count = 0;
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            if (i == s_local_slot) continue;
            if (!s_roster[i].active) continue;
            s_pending_ack_count++;
            s_expected_ack_count++;
            if (s_transport_send)
                s_transport_send(s_roster[i].id, req_buf, 4);
        }

        if (s_expected_ack_count == 0) {
            /* No remote players -- connection lost */
            TD5_LOG_W(NET_LOG, "Resync barrier: no remote players, connection lost");
            s_connection_lost = 1;
            return 0;
        }

        /* 3. Wait for all clients to respond with DXPRESYNC (type 11) */
        s_waiting_for_sync_barrier = 1;
        wait_result = WaitForSingleObject(s_evt_sync, SYNC_TIMEOUT_MS);
        s_waiting_for_sync_barrier = 0;

        if (wait_result != WAIT_OBJECT_0) {
            TD5_LOG_W(NET_LOG, "Host resync barrier timed out");
            return 0;
        }

        /* 4. Decrement generation (one barrier cycle complete) */
        InterlockedDecrement(&s_sync_generation);
        ResetEvent(s_evt_sync);

        TD5_LOG_I(NET_LOG, "Host resync barrier cycle complete, remaining=%ld",
                  (long)s_sync_generation);
    }

    /* 5. Reset sync sequence after full barrier drain */
    s_sync_sequence = 0;
    return 1;
}

/**
 * Client-side resync barrier.
 * Called from HandlePadClient when s_sync_generation != 0.
 *
 * Flow:
 *   1. Refresh roster
 *   2. Send DXPRESYNC (type 11) to host
 *   3. Wait on SyncEvent (20s timeout) for DXPRESYNCACK
 *   4. On success: decrement s_sync_generation, loop if still > 0
 *
 * Returns 1 on success, 0 on timeout/failure.
 */
static int run_resync_barrier_client(void)
{
    while (InterlockedCompareExchange(&s_sync_generation, 0, 0) != 0) {
        DWORD wait_result;
        uint32_t resync_buf[1] = { TD5_DXPRESYNC };
        uint32_t host_id = 0;
        int i;

        /* Check for host migration: if we became host, switch to host path */
        if (s_is_host) {
            TD5_LOG_I(NET_LOG, "Client detected host migration, switching to host barrier");
            return run_resync_barrier_host();
        }

        TD5_LOG_I(NET_LOG, "Client resync barrier: generation=%ld",
                  (long)s_sync_generation);

        /* 1. Refresh roster */
        refresh_roster();

        /* 2. Find host and send DXPRESYNC */
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            if (s_roster[i].active && i != s_local_slot) {
                host_id = s_roster[i].id;
                break; /* In a proper implementation, track the host slot explicitly */
            }
        }

        if (s_transport_send)
            s_transport_send(host_id, resync_buf, 4);

        /* 3. Wait for DXPRESYNCACK from host */
        s_waiting_for_sync_barrier = 1;
        ResetEvent(s_evt_sync);
        wait_result = WaitForSingleObject(s_evt_sync, SYNC_TIMEOUT_MS);
        s_waiting_for_sync_barrier = 0;

        if (wait_result != WAIT_OBJECT_0) {
            TD5_LOG_W(NET_LOG, "Client resync barrier timed out");
            return 0;
        }

        /* 4. Decrement generation */
        InterlockedDecrement(&s_sync_generation);
        ResetEvent(s_evt_sync);

        TD5_LOG_I(NET_LOG, "Client resync barrier cycle complete, remaining=%ld",
                  (long)s_sync_generation);
    }

    /* Reset sync sequence */
    s_sync_sequence = 0;
    return 1;
}

/* ========================================================================
 * Worker Thread Start / Stop
 *
 * Mirrors StartDirectPlayWorker (0x1000bfb0) and
 * ShutdownDirectPlayWorker (0x1000c050).
 * ======================================================================== */

static int start_worker(void)
{
    /* Create 4 events */
    if (!s_evt_receive) {
        s_evt_receive = CreateEventA(NULL, TRUE, FALSE, NULL); /* manual-reset */
        s_receive_event_is_ws2 = 0;
    }
    s_evt_stop      = CreateEventA(NULL, TRUE,  FALSE, NULL); /* manual-reset */
    s_evt_frame_ack = CreateEventA(NULL, FALSE, FALSE, NULL); /* auto-reset */
    s_evt_sync      = CreateEventA(NULL, TRUE,  FALSE, NULL); /* manual-reset */

    if (!s_evt_receive || !s_evt_stop || !s_evt_frame_ack || !s_evt_sync) {
        TD5_LOG_E(NET_LOG, "Failed to create events");
        return 0;
    }

    /* Create worker thread */
    s_worker_thread = CreateThread(NULL, 0, worker_thread_proc, NULL, 0, &s_worker_thread_id);
    if (!s_worker_thread) {
        TD5_LOG_E(NET_LOG, "Failed to create worker thread");
        return 0;
    }

    TD5_LOG_I(NET_LOG, "Worker started (thread=%lu)", (unsigned long)s_worker_thread_id);
    return 1;
}

static void stop_worker(void)
{
    if (s_evt_stop) {
        /* Signal stop event */
        SetEvent(s_evt_stop);

        /* Wait for worker thread to exit */
        if (s_worker_thread) {
            WaitForSingleObject(s_worker_thread, 5000);
            CloseHandle(s_worker_thread);
            s_worker_thread = NULL;
        }
    }

    /* Close event handles */
    if (s_evt_receive) {
        if (s_receive_event_is_ws2) {
            WSACloseEvent((WSAEVENT)s_evt_receive);
        } else {
            CloseHandle(s_evt_receive);
        }
        s_evt_receive = NULL;
        s_receive_event_is_ws2 = 0;
        s_ws2_event = WSA_INVALID_EVENT;
    }
    if (s_evt_stop)      { CloseHandle(s_evt_stop);      s_evt_stop      = NULL; }
    if (s_evt_frame_ack) { CloseHandle(s_evt_frame_ack); s_evt_frame_ack = NULL; }
    if (s_evt_sync)      { CloseHandle(s_evt_sync);      s_evt_sync      = NULL; }
}

/* ========================================================================
 * Public API: Init / Shutdown / Tick
 * ======================================================================== */

/**
 * Initialize the network subsystem.
 * Mirrors DXPlay::Environment() + DXPlay::Create().
 *
 * Zeros all runtime state, resets ring buffer indices, creates 4 events
 * and starts the worker thread.
 */
int td5_net_init(void)
{
    if (s_initialized) {
        TD5_LOG_W(NET_LOG, "td5_net_init called when already initialized");
        return 1;
    }

    /* Zero all state (mirrors Environment() zeroing 0x2FA + 0x304 dwords) */
    memset(s_roster, 0, sizeof(s_roster));
    memset(&s_session, 0, sizeof(s_session));
    memset(s_enum_sessions, 0, sizeof(s_enum_sessions));
    s_is_host = 0;
    s_is_client = 0;
    s_active = 0;
    s_connection_lost = 0;
    s_local_slot = 0;
    s_player_count = 0;
    s_enum_session_count = 0;
    s_connection_count = 0;
    s_selected_connection = -1;
    s_sync_sequence = 0;
    InterlockedExchange(&s_sync_generation, 0);
    s_waiting_for_sync_barrier = 0;
    s_waiting_for_frame_ack = 0;
    s_pending_ack_count = 0;
    s_expected_ack_count = 0;
    s_received_frame_dt = 0.0f;

    /* S10: connection-mode / port / UPnP / join state */
    s_conn_mode = TD5_NET_MODE_LAN;
    s_game_port = WS2_GAME_PORT;
    s_enable_upnp = 0;
    s_upnp_status = TD5_NET_UPNP_IDLE;
    s_upnp_mapped_port = 0;
    s_status_text[0] = '\0';
    s_local_ip[0] = '\0';
    s_last_beacon_ms = 0;
    s_local_player_name[0] = '\0';
    s_join_pending = 0;
    s_join_attempts = 0;
    s_join_last_ms = 0;

    /* S10b: lobby session config + per-slot info */
    s_host_password[0] = '\0';
    s_join_password[0] = '\0';
    s_join_nak_reason = 0;
    s_ping_last_ms = 0;
    s_roster_info_last_ms = 0;
    s_session_token = 0;
    {
        int li;
        for (li = 0; li < TD5_NET_MAX_PLAYERS; li++) {
            s_slot_latency[li] = -1;
            s_slot_name[li][0] = '\0';
        }
    }

    memset(s_player_sync_table, 0, sizeof(s_player_sync_table));
    memset(s_player_sync_received, 0, sizeof(s_player_sync_received));
    memset(&s_outbound_frame, 0, sizeof(s_outbound_frame));
    s_nb_host_started = 0;   /* [#5] reset non-blocking lockstep round state */
    s_nb_client_sent  = 0;

    /* [round F FA] lockstep reliability state + the sim-knob hash */
    if (!s_ls_cs_init) {
        InitializeCriticalSection(&s_ls_cs);
        s_ls_cs_init = 1;
    }
    InterlockedExchange(&s_ls_start_unacked, 0);
    InterlockedExchange(&s_ls_cl_start_acked, 0);
    InterlockedExchange(&s_ls_leave_deferred, 0);
    s_ls_start_len = 0;
    ls_begin_lockstep();
    s_sim_knob_hash = net_sim_knob_hash(&s_sim_knob_count);
    TD5_LOG_I(NET_LOG, "lockstep reliability: %s (resend %d ms, drop after %d ms silent, "
              "waiting shown after %d ms)", net_ls_reliable() ? "ON" : "OFF (v2 behaviour)",
              net_ls_resend_ms(), net_ls_drop_ms(), td5_net_wait_show_ms());

    s_evt_receive = NULL;
    s_evt_stop = NULL;
    s_evt_frame_ack = NULL;
    s_evt_sync = NULL;
    s_receive_event_is_ws2 = 0;

    /* Install Winsock2 UDP transport backend */
    s_transport_send        = ws2_transport_send;
    s_transport_recv        = ws2_transport_recv;
    s_transport_init        = ws2_transport_init;
    s_transport_host        = ws2_transport_host;
    s_transport_join        = ws2_transport_join;
    s_transport_join_direct = ws2_transport_join_direct;
    s_transport_enum        = ws2_transport_enum;
    s_transport_shutdown    = ws2_transport_shutdown;

    /* Reset ring buffer */
    ring_reset();

    if (s_transport_init && !s_transport_init()) {
        TD5_LOG_E(NET_LOG, "Failed to initialize transport backend");
        return 0;
    }

    /* Start worker thread + 4 events */
    if (!start_worker()) {
        TD5_LOG_E(NET_LOG, "Failed to start network worker");
        if (s_transport_shutdown) {
            s_transport_shutdown();
        }
        return 0;
    }

    s_initialized = 1;
    TD5_LOG_I(NET_LOG, "Network subsystem initialized");
    return 1;
}

/**
 * Shutdown the network subsystem.
 * Mirrors DXPlay::Destroy() -> ShutdownDirectPlayWorker().
 */
void td5_net_shutdown(void)
{
    if (!s_initialized)
        return;

    TD5_LOG_I(NET_LOG, "Shutting down network subsystem");
    td5_net_log_stats("shutdown");

    /* S31: tell the peers we're leaving BEFORE tearing the transport down,
     * so a host quit doesn't leave clients sitting in a dead lobby (the
     * DXPDISCONNECT handler sets s_connection_lost on the receivers). */
    if ((s_is_host || s_is_client) && s_transport_send)
        td5_net_send(TD5_DXPDISCONNECT, NULL, 0);

    /* Stop worker thread and close events */
    stop_worker();

    /* S10: release any UPnP port-mapping we opened for the host game port. */
    if (s_upnp_mapped_port) {
        td5_upnp_unmap_port(s_upnp_mapped_port, 1 /*UDP*/);
        s_upnp_mapped_port = 0;
        s_upnp_status = TD5_NET_UPNP_IDLE;
    }

    /* Notify transport */
    if (s_transport_shutdown)
        s_transport_shutdown();

    /* Clear state */
    s_active = 0;
    s_is_host = 0;
    s_is_client = 0;
    s_connection_lost = 0;
    s_player_count = 0;

    ring_reset();

    s_initialized = 0;
    TD5_LOG_I(NET_LOG, "Network subsystem shut down");
}

/**
 * Per-frame network tick. Called from the main game loop.
 * Processes any pending ring buffer messages that need game-thread action.
 */
void td5_net_tick(void)
{
    uint32_t now;

    if (!s_initialized)
        return;

    now = td5_plat_time_ms();

    /* [round F FA] Clients that left or were dropped mid-race leave the
     * roster only once the lockstep is over (the roster is sim state). */
    if (s_is_host && !s_active && s_ls_leave_deferred) {
        uint32_t m = (uint32_t)InterlockedExchange(&s_ls_leave_deferred, 0);
        int i;
        for (i = 1; i < TD5_NET_MAX_PLAYERS; i++)
            if ((m & (1u << i)) && s_roster[i].active) {
                TD5_LOG_I(NET_LOG, "lockstep over: removing slot %d (left / dropped mid-race)", i);
                host_remove_slot(i);
            }
        InterlockedExchange(&s_ls_dropped, 0);
    }

    /* Poll the discovery socket for QUERY (-> ANNOUNCE) and the legacy
       discovery-socket join path. The primary join now rides the game socket. */
    if (s_ws2_disc_socket != INVALID_SOCKET) {
        DiscoveryMsg disc_msg;
        SOCKADDR_IN from_addr;
        int from_len, ret;
        int max_polls = 16;

        while (max_polls-- > 0) {
            from_len = (int)sizeof(from_addr);
            ret = recvfrom(s_ws2_disc_socket, (char *)&disc_msg, sizeof(disc_msg), 0,
                           (struct sockaddr *)&from_addr, &from_len);
            if (ret < WS2_DISCOVERY_MSG_V0_SIZE)
                break;
            /* v0 peers omit the trailing proto_version; zero it so the join
             * gate sees 0 rather than whatever the last packet left behind. */
            if (ret < WS2_DISCOVERY_MSG_VER_SIZE)
                disc_msg.proto_version = 0u;
            if (ret < (int)sizeof(DiscoveryMsg))
                disc_msg.sim_knob_hash = 0u;   /* [round F FA] pre-v3 */
            if (disc_msg.magic != WS2_DISCOVERY_MAGIC)
                continue;

            switch (disc_msg.disc_type) {
            case WS2_DISC_QUERY:
                if (s_is_host && !s_session.sealed) {
                    DiscoveryMsg announce;
                    memset(&announce, 0, sizeof(announce));
                    announce.magic = WS2_DISCOVERY_MAGIC;
                    announce.disc_type = WS2_DISC_ANNOUNCE;
                    strncpy(announce.session_name, s_session.name,
                            sizeof(announce.session_name) - 1);
                    announce.player_count = (uint32_t)s_player_count;
                    announce.max_players  = s_session.max_players;
                    announce.game_type    = s_session.game_type;
                    announce.sealed       = (uint32_t)s_session.sealed;
                    announce.game_port    = (uint16_t)s_game_port;
                    announce.proto_version = (uint32_t)TD5_NET_PROTO_VERSION;
                    sendto(s_ws2_disc_socket, (const char *)&announce,
                           sizeof(announce), 0,
                           (const struct sockaddr *)&from_addr,
                           (int)sizeof(from_addr));
                }
                break;

            case WS2_DISC_JOIN_REQ:
                if (s_is_host)
                    ws2_handle_join_request(&from_addr, disc_msg.proto_version,
                                            disc_msg.sim_knob_hash);
                break;

            case WS2_DISC_JOIN_ACK:
                /* [round X item 6] only the dialled host may assign our slot.
                 * (The discovery socket is bound on the host side only, so a
                 * client does not reach this today; kept consistent.) */
                if (!s_is_host && s_local_slot < 0 && !ws2_from_host(&from_addr)) {
                    ws2_log_dropped_control(WS2_DISC_JOIN_ACK, &from_addr, "legacy ACK not from the dialled host");
                    break;
                }
                if (!s_is_host && s_local_slot < 0) {
                    /* [SEC 2026-06-15] Validate the assigned slot BEFORE storing
                     * it: an out-of-range value used to persist in s_local_slot
                     * (only the roster write was guarded) and could later index
                     * s_player_sync_table[] out of bounds. Mirrors the primary
                     * game-socket JOIN_ACK path in ws2_handle_game_control. */
                    int slot = (int)disc_msg.assigned_slot;
                    if (slot >= 0 && slot < TD5_NET_MAX_PLAYERS) {
                        s_local_slot = slot;
                        s_session_token = disc_msg.session_token;  /* [SEC] */
                        s_roster[slot].id = disc_msg.assigned_id;
                        s_roster[slot].active = 1;
                        TD5_LOG_I(NET_LOG, "Assigned slot %d, id %u",
                                  slot, disc_msg.assigned_id);
                    }
                }
                break;

            default:
                break;
            }
        }
    }

    /* S10: periodic LAN ANNOUNCE beacon so passive listeners can find an open
       host without first sending a QUERY. */
    if (s_is_host && s_conn_mode == TD5_NET_MODE_LAN && !s_session.sealed &&
        s_ws2_disc_socket != INVALID_SOCKET && (now - s_last_beacon_ms) >= 1000) {
        DiscoveryMsg announce;
        SOCKADDR_IN bcast;
        memset(&announce, 0, sizeof(announce));
        announce.magic = WS2_DISCOVERY_MAGIC;
        announce.disc_type = WS2_DISC_ANNOUNCE;
        strncpy(announce.session_name, s_session.name, sizeof(announce.session_name) - 1);
        announce.player_count = (uint32_t)s_player_count;
        announce.max_players  = s_session.max_players;
        announce.game_type    = s_session.game_type;
        announce.sealed       = (uint32_t)s_session.sealed;
        announce.game_port    = (uint16_t)s_game_port;
        announce.proto_version = (uint32_t)TD5_NET_PROTO_VERSION;
        memset(&bcast, 0, sizeof(bcast));
        bcast.sin_family = AF_INET;
        /* [round F FA] loopback-only: the beacon goes to 127.0.0.1, not the LAN */
        bcast.sin_addr.s_addr = net_bind_loopback() ? htonl(INADDR_LOOPBACK)
                                                    : htonl(INADDR_BROADCAST);
        bcast.sin_port = htons(WS2_DISCOVERY_PORT);
        sendto(s_ws2_disc_socket, (const char *)&announce, sizeof(announce), 0,
               (const struct sockaddr *)&bcast, (int)sizeof(bcast));
        s_last_beacon_ms = now;
    }

    /* S10: client JOIN_REQ retry until the host assigns a slot (JOIN_ACK). */
    if (s_join_pending) {
        if (s_local_slot >= 0) {
            s_join_pending = 0;
            net_build_status_text();
            TD5_LOG_I(NET_LOG, "Join complete: local slot %d", s_local_slot);
        } else if ((now - s_join_last_ms) >= 500) {
            if (s_join_attempts >= 12) {       /* ~6 s of retries */
                s_join_pending = 0;
                s_connection_lost = 1;
                TD5_LOG_W(NET_LOG, "Join timed out (no JOIN_ACK from host)");
            } else {
                ws2_send_join_request(s_local_player_name);
                s_join_attempts++;
                s_join_last_ms = now;
            }
        }
    }

    /* S10b: host lobby keepalive — RTT pings + per-slot names/latency broadcast
       (lobby phase only; lockstep frame sync owns the wire once the race starts). */
    if (s_is_host && !s_active) {
        if ((now - s_ping_last_ms) >= 1000) {
            ws2_send_pings();
            s_ping_last_ms = now;
        }
        if ((now - s_roster_info_last_ms) >= 1000) {
            ws2_broadcast_roster_info();
            s_roster_info_last_ms = now;
        }
    }
}

/* ========================================================================
 * Public API: Session Management
 * ======================================================================== */

/**
 * Create a new multiplayer session (host path).
 * Mirrors DXPlay::NewSession().
 *
 * Flow:
 *   1. Fill session descriptor with name, max_players, game_type, seed
 *   2. Open session via transport (DPOPEN_CREATE equivalent)
 *   3. Set s_is_host = 1, s_is_client = 1
 *   4. Create local player in slot 0
 *   5. Refresh roster and broadcast
 */
/* [SEC 2026-06-15] Generate the per-session auth token (host, at session
 * create). High-res QPC + wall clock so an off-path attacker that never saw
 * the JOIN handshake cannot predict it; deliberately kept OUT of the CRT
 * rand() stream (lockstep determinism). Never 0 (reserved "unknown") and never
 * the discovery magic (that value would collide with the control-message tag
 * used to demux datagrams on the wire). */
static uint32_t net_make_session_token(void)
{
    LARGE_INTEGER qpc;
    uint32_t t;
    QueryPerformanceCounter(&qpc);
    t = (uint32_t)qpc.QuadPart
        ^ ((uint32_t)(qpc.QuadPart >> 32) * 2654435761u)
        ^ (td5_plat_time_ms() * 40503u);
    if (t == 0) t = 0xA5A5A5A5u;
    if (t == WS2_DISCOVERY_MAGIC) t ^= 0xFFFFFFFFu;
    return t;
}

/* True if <dotted> is an RFC1918 / CGNAT / link-local IPv4 address -- i.e. NOT a
 * public internet address. Used to detect double-NAT: if the IGD's own WAN IP is
 * private, a UPnP-opened port is still unreachable from the internet. */
static int net_ip_is_private(const char *dotted)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!dotted || !dotted[0]) return 0;
    if (sscanf(dotted, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 0;
    if (a == 10)                          return 1;  /* 10.0.0.0/8         */
    if (a == 172 && b >= 16 && b <= 31)   return 1;  /* 172.16.0.0/12      */
    if (a == 192 && b == 168)             return 1;  /* 192.168.0.0/16     */
    if (a == 100 && b >= 64 && b <= 127)  return 1;  /* 100.64.0.0/10 CGNAT*/
    if (a == 169 && b == 254)             return 1;  /* 169.254.0.0/16 LL  */
    if (a == 127 || a == 0)               return 1;  /* loopback / unspec  */
    return 0;
}

/**
 * Build the human-readable host/connect status line for the lobby UI
 * (local IP + port, plus UPnP outcome when hosting Direct).
 */
static void net_build_status_text(void)
{
    const char *ip = s_local_ip[0] ? s_local_ip : "?";

    if (s_is_host) {
        if (s_conn_mode == TD5_NET_MODE_DIRECT) {
            /* [ITEM 4 2026-06-16] Distinguish the three UPnP outcomes clearly --
             * MAPPED (router opened the port), FAILED (router refused / no IGD
             * found -> forward manually), DISABLED (UPnP off in setup). Always
             * name the UDP port the user must forward in the non-mapped cases. */
            switch (s_upnp_status) {
            case TD5_NET_UPNP_MAPPED:
                snprintf(s_status_text, sizeof(s_status_text),
                         "Host %s:%d  -  UPnP: port opened on router",
                         ip, s_game_port);
                break;
            case TD5_NET_UPNP_DOUBLE_NAT:
                snprintf(s_status_text, sizeof(s_status_text),
                         "Host %s:%d  -  UPnP ok but DOUBLE-NAT (WAN %s) - forward UDP %d on upstream router",
                         ip, s_game_port,
                         s_external_ip[0] ? s_external_ip : "private", s_game_port);
                break;
            case TD5_NET_UPNP_MAPPING:
                snprintf(s_status_text, sizeof(s_status_text),
                         "Host %s:%d  -  UPnP: mapping port...",
                         ip, s_game_port);
                break;
            case TD5_NET_UPNP_PORT_CONFLICT:
                snprintf(s_status_text, sizeof(s_status_text),
                         "Host %s:%d  -  UPnP: UDP %d already forwarded on router - remove that rule or change port",
                         ip, s_game_port, s_game_port);
                break;
            case TD5_NET_UPNP_FAILED:
                snprintf(s_status_text, sizeof(s_status_text),
                         "Host %s:%d  -  UPnP: no router or mapping refused - forward UDP %d manually",
                         ip, s_game_port, s_game_port);
                break;
            case TD5_NET_UPNP_UNAVAILABLE:
                snprintf(s_status_text, sizeof(s_status_text),
                         "Host %s:%d  -  UPnP OFF - forward UDP %d manually",
                         ip, s_game_port, s_game_port);
                break;
            default:
                snprintf(s_status_text, sizeof(s_status_text),
                         "Host %s:%d", ip, s_game_port);
                break;
            }
        } else {
            snprintf(s_status_text, sizeof(s_status_text),
                     "Hosting LAN game on %s:%d", ip, s_game_port);
        }
    } else if (s_is_client) {
        if (s_local_slot >= 0)   /* JOIN_ACK received -> we are in */
            snprintf(s_status_text, sizeof(s_status_text),
                     "Connected to %s:%u",
                     inet_ntoa(s_ws2_host_addr.sin_addr),
                     (unsigned)ntohs(s_ws2_host_addr.sin_port));
        else
            snprintf(s_status_text, sizeof(s_status_text),
                     "Connecting to %s:%u ...",
                     inet_ntoa(s_ws2_host_addr.sin_addr),
                     (unsigned)ntohs(s_ws2_host_addr.sin_port));
    } else {
        s_status_text[0] = '\0';
    }
}

/** Shared client-join finalize: set flags, store name, kick off the
 *  game-socket JOIN handshake (retried by td5_net_tick). */
static void net_begin_client_join(const char *player_name)
{
    s_is_host = 0;
    s_is_client = 1;
    s_connection_lost = 0;
    s_local_slot = -1;            /* assigned by host via JOIN_ACK / DXPROSTER */
    s_session_token = 0;          /* [SEC] learned from the host's JOIN_ACK */
    memset(s_roster, 0, sizeof(s_roster));

    if (player_name)
        snprintf(s_local_player_name, sizeof(s_local_player_name), "%s", player_name);
    else
        s_local_player_name[0] = '\0';

    ResetEvent(s_evt_frame_ack);

    s_join_nak_reason = 0;   /* clear any prior rejection before this attempt */
    s_client_last_host_ms = 0;   /* [ITEM 3] host-keepalive watchdog: none seen yet */
    s_join_pending = 1;
    ws2_send_join_request(s_local_player_name);
    s_join_attempts = 1;
    s_join_last_ms = td5_plat_time_ms();

    net_build_status_text();
}

/**
 * Host with an explicit game port and optional UPnP IGD port-mapping.
 * Mirrors DXPlay::NewSession() with the S10 transport extensions.
 */
int td5_net_create_session_ex(const char *name, const char *player_name,
                              int max_players, int game_port, int enable_upnp)
{
    if (!s_initialized) {
        TD5_LOG_E(NET_LOG, "Cannot create session: not initialized");
        return 0;
    }

    if (max_players < 1) max_players = 1;
    if (max_players > TD5_NET_MAX_PLAYERS) max_players = TD5_NET_MAX_PLAYERS;

    /* S10: the transport host path reads s_game_port / s_enable_upnp. */
    s_game_port = (game_port > 0 && game_port <= 65535) ? game_port : WS2_GAME_PORT;
    s_enable_upnp = enable_upnp ? 1 : 0;
    if (s_enable_upnp && net_bind_loopback()) {   /* [round F FA] loopback-only: no router mapping */
        TD5_LOG_I(NET_LOG, "UPnP skipped: netplay bound to loopback (TD5RE_NET_BIND_ADDR)");
        s_enable_upnp = 0;
    }
    s_upnp_status = TD5_NET_UPNP_IDLE;

    /* [SEC 2026-06-15] Mint this session's auth token. Sent to each client in
     * its JOIN_ACK (after the password gate) and required on every DXPTYPE
     * datagram thereafter -- see ws2_transport_send / _recv. */
    s_session_token = net_make_session_token();

    /* Fill session info */
    memset(&s_session, 0, sizeof(s_session));
    if (name) {
        strncpy(s_session.name, name, sizeof(s_session.name) - 1);
        s_session.name[sizeof(s_session.name) - 1] = '\0';
    }
    s_session.max_players = (uint32_t)max_players;
    s_session.player_count = 1;
    s_session.seed = td5_plat_time_ms();
    s_session.sealed = 0;

    /* Ask transport to host (binds the game port + runs UPnP if requested) */
    if (s_transport_host) {
        if (!s_transport_host(name, max_players)) {
            TD5_LOG_E(NET_LOG, "Transport failed to host session");
            return 0;
        }
    }

    /* Set host flags */
    s_is_host = 1;
    s_is_client = 1;
    s_connection_lost = 0;

    /* Create local player in slot 0 */
    s_local_slot = 0;
    memset(s_roster, 0, sizeof(s_roster));
    s_roster[0].id = 1; /* host always gets ID 1 */
    s_roster[0].active = 1;
    if (player_name) {
        strncpy(s_roster[0].name, player_name, sizeof(s_roster[0].name) - 1);
        s_roster[0].name[sizeof(s_roster[0].name) - 1] = '\0';
        snprintf(s_local_player_name, sizeof(s_local_player_name), "%s", player_name);
    }
    s_player_count = 1;

    /* Reset frame ack event (manual-reset, create fresh for session) */
    ResetEvent(s_evt_frame_ack);

    /* Broadcast initial roster */
    broadcast_roster();

    net_build_status_text();

    TD5_LOG_I(NET_LOG, "Session created: \"%s\" (max=%d port=%d upnp=%d seed=%u) %s",
              s_session.name, max_players, s_game_port, s_enable_upnp,
              s_session.seed, s_status_text);
    return 1;
}

int td5_net_create_session(const char *name, const char *player_name, int max_players)
{
    /* LAN host convenience wrapper: default game port, no UPnP. */
    return td5_net_create_session_ex(name, player_name, max_players,
                                     WS2_GAME_PORT, 0);
}

/**
 * Join an existing session (client path).
 * Mirrors DXPlay::JoinSession().
 *
 * Flow:
 *   1. Open session via transport (DPOPEN_JOIN equivalent)
 *   2. Create local player
 *   3. Set s_is_host = 0, s_is_client = 1
 *   4. Wait for roster from host
 */
int td5_net_join_session(int session_index, const char *player_name)
{
    if (!s_initialized) {
        TD5_LOG_E(NET_LOG, "Cannot join session: not initialized");
        return 0;
    }

    if (session_index < 0 || session_index >= s_enum_session_count) {
        TD5_LOG_E(NET_LOG, "Invalid session index %d (count=%d)",
                  session_index, s_enum_session_count);
        return 0;
    }

    s_conn_mode = TD5_NET_MODE_LAN;

    /* Point the transport at the discovered host + bind a local game socket. */
    if (s_transport_join) {
        if (!s_transport_join(session_index)) {
            TD5_LOG_E(NET_LOG, "Transport failed to join session %d", session_index);
            return 0;
        }
    }

    net_begin_client_join(player_name);

    TD5_LOG_I(NET_LOG, "Join(LAN) session %d as \"%s\"",
              session_index, player_name ? player_name : "(unnamed)");
    return 1;
}

/**
 * Join an explicit host by IP[:port] -- no enumeration (Direct mode).
 * The JOIN handshake rides the game socket so it works across routers when the
 * host's port is reachable (e.g. opened via UPnP).
 */
int td5_net_join_direct(const char *host_ip, int game_port, const char *player_name)
{
    if (!s_initialized) {
        TD5_LOG_E(NET_LOG, "Cannot join: not initialized");
        return 0;
    }
    if (!host_ip || !host_ip[0]) {
        TD5_LOG_E(NET_LOG, "Join(direct): empty host IP");
        return 0;
    }
    if (game_port <= 0 || game_port > 65535)
        game_port = WS2_GAME_PORT;

    s_conn_mode = TD5_NET_MODE_DIRECT;
    s_game_port = game_port;

    if (s_transport_join_direct) {
        if (!s_transport_join_direct(host_ip, game_port)) {
            TD5_LOG_E(NET_LOG, "Transport failed to join %s:%d", host_ip, game_port);
            return 0;
        }
    }

    net_begin_client_join(player_name);

    TD5_LOG_I(NET_LOG, "Join(direct) %s:%d as \"%s\"",
              host_ip, game_port, player_name ? player_name : "(unnamed)");
    return 1;
}

/* ========================================================================
 * Public API: S10 connection-mode + status
 * ======================================================================== */

int td5_net_set_mode(int mode)
{
    if (mode != TD5_NET_MODE_LAN && mode != TD5_NET_MODE_DIRECT)
        return 0;
    s_conn_mode = mode;
    TD5_LOG_I(NET_LOG, "Connection mode set to %s",
              mode == TD5_NET_MODE_DIRECT ? "DIRECT" : "LAN");
    return 1;
}

int td5_net_get_mode(void)
{
    return s_conn_mode;
}

int td5_net_get_upnp_status(void)
{
    return s_upnp_status;
}

const char *td5_net_get_status_text(void)
{
    net_build_status_text();   /* [S31] live: "Connecting" flips to "Connected" */
    return s_status_text;
}

int td5_net_get_local_ip(char *buf, int len)
{
    if (!buf || len <= 0)
        return 0;
    if (s_local_ip[0]) {
        snprintf(buf, (size_t)len, "%s", s_local_ip);
        return 1;
    }
    if (td5_upnp_get_local_ip(buf, len)) {
        snprintf(s_local_ip, sizeof(s_local_ip), "%s", buf);
        return 1;
    }
    buf[0] = '\0';
    return 0;
}

/* --- S10b: lobby session limits + per-slot info --- */

void td5_net_set_session_limits(int max_players, const char *password)
{
    if (max_players < 2) max_players = 2;
    if (max_players > TD5_NET_MAX_PLAYERS) max_players = TD5_NET_MAX_PLAYERS;
    s_session.max_players = (uint32_t)max_players;
    if (password) {
        strncpy(s_host_password, password, sizeof(s_host_password) - 1);
        s_host_password[sizeof(s_host_password) - 1] = '\0';
    } else {
        s_host_password[0] = '\0';
    }
    TD5_LOG_I(NET_LOG, "Session limits: max=%d password=%s",
              max_players, s_host_password[0] ? "set" : "none");
    if (s_is_host)
        ws2_broadcast_roster_info();
}

int td5_net_get_max_players(void)
{
    return (int)s_session.max_players;
}

void td5_net_set_join_password(const char *password)
{
    if (password) {
        strncpy(s_join_password, password, sizeof(s_join_password) - 1);
        s_join_password[sizeof(s_join_password) - 1] = '\0';
    } else {
        s_join_password[0] = '\0';
    }
}

const char *td5_net_get_join_nak_detail(void)
{
    return s_join_nak_detail;
}

int td5_net_get_join_nak_reason(void)
{
    return s_join_nak_reason;
}

const char *td5_net_get_slot_name(int slot)
{
    if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS) return "";
    if (!s_roster[slot].active) return "";
    if (s_roster[slot].name[0]) return s_roster[slot].name;
    return s_slot_name[slot];
}

int td5_net_get_slot_latency_ms(int slot)
{
    if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS) return -1;
    return s_slot_latency[slot];
}

/**
 * Seal/unseal the session (prevent/allow new joins).
 * Mirrors DXPlay::SealSession().
 *
 * sealed=0: flags=0x44 (open)
 * sealed=1: flags=0x45 (DPSESSION_JOINDISABLED = closed)
 */
void td5_net_seal_session(int sealed)
{
    s_session.sealed = sealed;
    TD5_LOG_I(NET_LOG, "Session %s", sealed ? "sealed" : "unsealed");
    /* Transport layer would update session descriptor here */
}

/**
 * Clear the sync active flag (stop frame synchronization).
 * Mirrors DXPlay::UnSync() at 0x1000bd00.
 */
void td5_net_unsync(void)
{
    td5_net_log_stats("unsync");
    s_active = 0;
    TD5_LOG_I(NET_LOG, "Frame sync deactivated (unsync)");
}

/* ========================================================================
 * Public API: Per-Frame Sync
 * ======================================================================== */

/**
 * Host per-frame sync (HandlePadHost at 0x1000b680).
 *
 * Flow:
 *   1. Check for pending resync (generation != 0) -- run barrier protocol
 *   2. Copy player active flags to snapshot
 *   3. Wait on FrameAck event (20s) for all client inputs
 *   4. When all received:
 *      - Merge: for each slot, copy received controlBits (host uses local)
 *      - Write merged controlBits[0..5] into outbound frame
 *      - Write host's frameDeltaTime and syncSequence
 *      - Broadcast DXPFRAME (type 0, 0x80 bytes)
 *      - Increment syncSequence
 *      - Reset FrameAck event
 *   5. Return merged controlBits to caller
 *
 * @param control_bits  Array of 6 uint32_t -- on entry, [local_slot] has local input.
 *                      On return, all slots filled with merged input.
 * @param frame_dt      On entry, host's local normalized frame dt.
 *                      Unchanged on return (host is authoritative).
 * @return 1 on success, 0 on timeout/failure.
 */
/* [round F FA] The blocking (TD5RE_NET_RENDER_DECOUPLE=0) path, reliable
 * mode: the same round logic as the non-blocking path, polled until the round
 * completes. Liveness (TD5RE_NET_DROP_MS) replaces the fixed 20 s timeout. */
static int net_ls_blocking_round(uint32_t *control_bits, float *frame_dt)
{
    for (;;) {
        int r = s_is_host ? td5_net_host_frame_nb(control_bits, frame_dt)
                          : td5_net_client_frame_nb(control_bits, frame_dt);
        if (r > 0) return 1;
        if (r < 0) return 0;
        WaitForSingleObject(s_evt_frame_ack, 5);   /* wake early on a frame */
    }
}

int td5_net_handle_host_frame(uint32_t *control_bits, float *frame_dt)
{
    DWORD wait_result;
    int i;

    if (net_ls_reliable() && s_active && s_is_host)
        return net_ls_blocking_round(control_bits, frame_dt);

    if (!s_active || !s_is_host)
        return 0;

    /* 1. Check for pending resync */
    if (InterlockedCompareExchange(&s_sync_generation, 0, 0) != 0) {
        if (!run_resync_barrier_host())
            return 0;
    }

    if (s_connection_lost)
        return 0;

    /* 2. Store local input and mark as received */
    s_player_sync_table[s_local_slot] = control_bits[s_local_slot];
    s_player_sync_received[s_local_slot] = 1;

    /* Check if we are the only player (no wait needed) */
    if (count_active_remote_players() == 0) {
        /* Solo host -- no clients to wait for */
        goto merge_and_broadcast;
    }

    /* 3. Wait for all client inputs */
    s_waiting_for_frame_ack = 1;
    ResetEvent(s_evt_frame_ack);

    /* Check if already all received before waiting */
    {
        int all_received = 1;
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            if (i == s_local_slot) continue;
            if (!s_roster[i].active) continue;
            if (!s_player_sync_received[i]) {
                all_received = 0;
                break;
            }
        }
        if (all_received) goto done_waiting;
    }

    /* Wait in short slices so a peer quit (DXPDISCONNECT -> s_connection_lost)
     * aborts the barrier in <=250 ms instead of blocking the game thread for
     * the full 20 s timeout (the window reads as frozen). */
    {
        DWORD waited = 0;
        for (;;) {
            wait_result = WaitForSingleObject(s_evt_frame_ack, 250);
            if (wait_result == WAIT_OBJECT_0 || s_connection_lost) break;
            waited += 250;
            if (waited >= SYNC_TIMEOUT_MS) break;
        }
    }
    if (wait_result != WAIT_OBJECT_0) {
        s_waiting_for_frame_ack = 0;
        TD5_LOG_W(NET_LOG, "Host HandlePadHost: %s waiting for client inputs",
                  s_connection_lost ? "connection lost" : "timed out");
        return 0; /* Caller quits the race */
    }

done_waiting:
    s_waiting_for_frame_ack = 0;

    /* Check if resync was triggered during the wait */
    if (InterlockedCompareExchange(&s_sync_generation, 0, 0) != 0) {
        if (!run_resync_barrier_host())
            return 0;
    }

merge_and_broadcast:
    /* 4. Merge: build outbound frame with all players' controlBits */
    memset(&s_outbound_frame, 0, sizeof(s_outbound_frame));
    s_outbound_frame.msg_type = TD5_DXPFRAME;

    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        if (s_roster[i].active) {
            s_outbound_frame.control_bits[i] = s_player_sync_table[i];
        } else {
            s_outbound_frame.control_bits[i] = 0;
        }
    }

    s_outbound_frame.frame_delta_time = *frame_dt;
    s_outbound_frame.sync_sequence = s_sync_sequence;

    /* Reset per-frame receive flags BEFORE broadcasting [S31 deadlock fix]:
     * a client sends its NEXT frame the instant the broadcast lands, and on
     * a low-latency link that next frame can beat a post-broadcast wipe --
     * its received flag would be erased and both sides stall to the 20 s
     * timeout. Clearing first is race-free: no client can send frame N+1
     * until it has seen broadcast N. */
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        s_player_sync_received[i] = 0;

    /* Broadcast to all players (DPID=0 = broadcast) */
    send_frame_to_all(&s_outbound_frame);

    /* Increment sequence counter */
    s_sync_sequence++;

    /* 5. Copy merged controlBits back to caller */
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        control_bits[i] = s_outbound_frame.control_bits[i];

    return 1;
}

/**
 * Client per-frame sync (HandlePadClient at 0x1000b8b0).
 *
 * Flow:
 *   1. Check for pending resync -- if client has become host, call
 *      HandlePadHost instead (host migration). Otherwise run client barrier.
 *   2. Package local controlBits[local_slot] into DXPFRAME message
 *   3. Send to host (targeted via host player ID)
 *   4. Wait on FrameAck event (20s) for host's broadcast
 *   5. Copy controlBits[0..5] from received broadcast
 *   6. Copy host's frameDeltaTime into local timing
 *   7. Validate syncSequence
 *   8. Return authoritative frame data to caller
 *
 * @param control_bits  Array of 6 uint32_t -- on entry, [local_slot] has local input.
 *                      On return, all slots filled with host's merged input.
 * @param frame_dt      On return, host's authoritative frame dt.
 * @return 1 on success, 0 on timeout/failure.
 */
int td5_net_handle_client_frame(uint32_t *control_bits, float *frame_dt)
{
    DWORD wait_result;
    TD5_NetFrame send_frame;
    uint32_t host_id = 0;
    int i;

    if (net_ls_reliable() && s_active && !s_connection_lost)
        return net_ls_blocking_round(control_bits, frame_dt);

    if (!s_active || s_connection_lost)
        return 0;

    /* 1. Check for pending resync */
    if (InterlockedCompareExchange(&s_sync_generation, 0, 0) != 0) {
        /* If we became host during resync, switch to host path */
        if (s_is_host) {
            TD5_LOG_I(NET_LOG, "Client promoted to host during resync, calling host handler");
            return td5_net_handle_host_frame(control_bits, frame_dt);
        }
        if (!run_resync_barrier_client())
            return 0;
    }

    /* 2. Package local input into DXPFRAME */
    memset(&send_frame, 0, sizeof(send_frame));
    send_frame.msg_type = TD5_DXPFRAME;
    if (s_local_slot >= 0 && s_local_slot < TD5_NET_MAX_PLAYERS)
        send_frame.control_bits[s_local_slot] = control_bits[s_local_slot];

    /* 3. Send to host */
    /* Find host's player ID (first active slot that is not us, or slot 0) */
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        if (s_roster[i].active && i != s_local_slot) {
            host_id = s_roster[i].id;
            break;
        }
    }

    /* 4. Arm the wait BEFORE sending [S31 deadlock fix]: on a low-latency
     * link the host's broadcast can land before a post-send ResetEvent, and
     * resetting then throws the auto-reset signal away -> both sides stall
     * to the 20 s timeout. The broadcast for THIS frame cannot precede our
     * own send (the host needs our input to merge), so arming first is
     * race-free. */
    s_waiting_for_frame_ack = 1;
    ResetEvent(s_evt_frame_ack);

    if (s_transport_send)
        s_transport_send(host_id, &send_frame, FRAME_MSG_SIZE);

    /* Sliced wait: see the host-side comment -- bail fast on a dead link. */
    {
        DWORD waited = 0;
        for (;;) {
            wait_result = WaitForSingleObject(s_evt_frame_ack, 250);
            if (wait_result == WAIT_OBJECT_0 || s_connection_lost) break;
            waited += 250;
            if (waited >= SYNC_TIMEOUT_MS) break;
        }
    }
    s_waiting_for_frame_ack = 0;

    if (wait_result != WAIT_OBJECT_0) {
        TD5_LOG_W(NET_LOG, "Client HandlePadClient: %s waiting for host broadcast",
                  s_connection_lost ? "connection lost" : "timed out");
        return 0; /* Caller quits the race */
    }

    /* Check if resync was triggered during the wait */
    if (InterlockedCompareExchange(&s_sync_generation, 0, 0) != 0) {
        if (s_is_host)
            return td5_net_handle_host_frame(control_bits, frame_dt);
        if (!run_resync_barrier_client())
            return 0;
    }

    /* 5. Copy merged controlBits from received broadcast */
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        control_bits[i] = s_player_sync_table[i];

    /* 6. Copy host's authoritative frame dt */
    *frame_dt = s_received_frame_dt;

    /* 7. syncSequence validated in handle_frame() */

    return 1;
}

/* ============================================================================
 * Non-blocking lockstep (render-decouple, #5 2026-06-19)
 *
 * The blocking handle_host/client_frame above stall the GAME THREAD until the
 * peer's packet lands, which chains the RENDER rate to the lockstep round-trip
 * (a 60 Hz host caps a 180 Hz client at 60). These split the exchange into
 * "send/store once" + "poll" so the caller can render an interpolated frame
 * while a round is in flight instead of blocking. One round == one 30 Hz tick;
 * the handshake keeps both peers on the same round, so it stays deterministic.
 *
 * Returns: 1 = round complete (control_bits filled with the merged input),
 *          0 = pending (call again next render frame),
 *         -1 = failed (connection lost / quit). State persists across calls
 *              within a round via s_nb_host_started / s_nb_client_sent.
 * ==========================================================================*/
int td5_net_host_frame_nb(uint32_t *control_bits, float *frame_dt)
{
    int i;
    if (!s_active || !s_is_host)
        return -1;
    if (InterlockedCompareExchange(&s_sync_generation, 0, 0) != 0) {
        if (!run_resync_barrier_host())
            return -1;
        s_nb_host_started = 0;
    }
    if (s_connection_lost)
        return -1;

    if (net_ls_reliable()) {
        TD5_NetFrame out;
        LsRound rec;
        uint32_t dropped, r;
        if (!s_nb_host_started) {
            ls_lock();
            ls_rj_round_open();   /* [round G GB] rejoin: schedule / hand the car back */
            /* [round G GB item 3] the input sampled now is for round + input delay */
            ls_in_put(s_local_slot, s_sync_sequence + (uint32_t)s_ls_delay,
                      control_bits[s_local_slot]);
            ls_unlock();
            s_nb_host_started = 1;
            s_ls_round_start_ms = ls_now();
        }
        ls_host_apply_drops();
        ls_lock();
        if (ls_host_wait_mask() != 0) {
            ls_unlock();
            return 0;   /* pending */
        }
        /* Merge, store for re-sends / rejoiners and open the next round under
         * the lock, so a client input for the next round that lands right after
         * the broadcast is already taken as the next round's. */
        r = s_sync_sequence;
        dropped = (uint32_t)s_ls_dropped;
        memset(&rec, 0, sizeof(rec));
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            uint32_t b = 0;
            if (s_roster[i].active && !(dropped & (1u << i))) ls_in_get(i, r, &b);
            rec.bits[i] = b;
        }
        /* [round F FA item 4] TD5RE_NET_PAUSE_HOST_ONLY=1: only the host's pause
         * request reaches the merged frame (decided here, once, for every peer). */
        if (net_pause_host_only())
            for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
                if (i != s_local_slot) rec.bits[i] &= ~(uint32_t)TD5_INPUT_NET_PAUSE;
        rec.dt      = *frame_dt;
        rec.dropped = dropped;
        {   /* [round F FA] stamp at most one race action into this round: the host's own
             * request first, then the first slot asking (RESTART only from the host) */
            int act = (int)s_ls_action_req;
            for (i = 0; i < TD5_NET_MAX_PLAYERS && !act; i++) {
                int a = (int)s_ls_slot_action[i];
                if (i == s_local_slot || (dropped & (1u << i))) continue;
                if (a == TD5_NET_ACTION_LOBBY || a == TD5_NET_ACTION_ENDRACE) act = a;
            }
            for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) InterlockedExchange(&s_ls_slot_action[i], 0);
            if (act) {
                rec.action = (uint32_t)act;
                rec.action_arg = (act == TD5_NET_ACTION_RESTART)
                    ? (ls_now() ^ (r * 0x9E3779B9u) ^ 0x5D1C0A3Bu) : 0u;
                InterlockedExchange(&s_ls_action_req, 0);
                TD5_LOG_I(NET_LOG, "lockstep: race action %d stamped into round %u", act, (unsigned)r);
            }
        }
        rec.rejoin_mask = ls_rj_mask();
        ls_store_put(r, &rec);
        s_sync_sequence++;
        ls_frame_from(r, &rec, &out);
        s_outbound_frame = out;
        ls_unlock();
        send_frame_to_all(&out);
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
            control_bits[i] = rec.bits[i];
        s_ls_applied_dropped = dropped;
        s_ls_applied_rejoin  = rec.rejoin_mask;
        s_ls_round_action = (int)rec.action;
        s_ls_round_action_arg = rec.action_arg;
        s_nb_host_started = 0;
        ls_round_done();
        return 1;
    }

    if (!s_nb_host_started) {
        s_player_sync_table[s_local_slot]    = control_bits[s_local_slot];
        s_player_sync_received[s_local_slot] = 1;
        s_nb_host_started = 1;
    }
    /* Non-blocking: are all active clients' inputs in yet? */
    if (count_active_remote_players() > 0) {
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            if (i == s_local_slot) continue;
            if (!s_roster[i].active) continue;
            if (!s_player_sync_received[i])
                return 0;   /* pending */
        }
    }
    /* All in -> merge + broadcast (mirrors handle_host_frame:merge_and_broadcast). */
    memset(&s_outbound_frame, 0, sizeof(s_outbound_frame));
    s_outbound_frame.msg_type = TD5_DXPFRAME;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        s_outbound_frame.control_bits[i] = s_roster[i].active ? s_player_sync_table[i] : 0;
    s_outbound_frame.frame_delta_time = *frame_dt;
    s_outbound_frame.sync_sequence    = s_sync_sequence;
    /* Reset receive flags BEFORE broadcasting (same deadlock-avoidance as the
     * blocking path: a client's next frame can beat a post-broadcast wipe). */
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        s_player_sync_received[i] = 0;
    send_frame_to_all(&s_outbound_frame);
    s_sync_sequence++;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        control_bits[i] = s_outbound_frame.control_bits[i];
    s_nb_host_started = 0;
    return 1;
}

int td5_net_client_frame_nb(uint32_t *control_bits, float *frame_dt)
{
    DWORD r;
    int i;
    if (!s_active || s_connection_lost)
        return -1;
    if (InterlockedCompareExchange(&s_sync_generation, 0, 0) != 0) {
        if (s_is_host) { s_nb_client_sent = 0; return td5_net_host_frame_nb(control_bits, frame_dt); }
        if (!run_resync_barrier_client())
            return -1;
        s_nb_client_sent = 0;
    }

    /* [round F FA] Round-numbered client path. "Round received" is read from
     * state (the worker moved s_sync_sequence past the round we submitted),
     * not from the auto-reset event, so nothing that waits on the event can
     * swallow a completed round. */
    if (net_ls_reliable()) {
        uint32_t now = ls_now();
        uint32_t cur = s_sync_sequence;            /* game thread owns the client's round */
        LsRound rec;
        /* [round G GB item 1] A rejoining player replays the race's rounds (no
         * input of its own) until its takeover round comes within the input delay. */
        if (s_cl_rj) {
            LONG t = s_cl_rj_takeover;
            if (!s_cl_rj_started) s_cl_rj_started = 1;
            if (s_cl_rj_over) {
                /* [round G GB] the race ended before the replay caught up: leave it the
                 * way everyone leaves a race (BACK TO LOBBY); the others list the slot DNF */
                InterlockedExchange(&s_cl_rj, 0);
                InterlockedExchange(&s_cl_rj_over, 0);
                TD5_LOG_W(NET_LOG, "lockstep: rejoin: the race ended during the replay (at my round %u) -> back to the lobby",
                          (unsigned)cur);
                for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) control_bits[i] = 0;
                s_ls_round_action = TD5_NET_ACTION_LOBBY;
                s_ls_round_action_arg = 0;
                return 1;
            }
            ls_rj_pull(now, cur);
#ifndef TD5RE_RELEASE
            {   /* DEV: TD5RE_NET_TEST_REPLAY_RATE=N caps the replay at N rounds/s, so a
                 * harness row can end the race while the replay still runs */
                static int rate = -2;
                static uint32_t rt0;
                if (rate == -2) rate = td5_env_int("TD5RE_NET_TEST_REPLAY_RATE", 0, 0, 100000);
                if (rate > 0) {
                    if (!rt0) rt0 = now;
                    if (cur > (uint32_t)((uint64_t)ls_since(now, rt0) * (uint32_t)rate / 1000u))
                        return 0;
                }
            }
#endif
            if (t >= 0 && cur + (uint32_t)s_ls_delay >= (uint32_t)t) {
                InterlockedExchange(&s_cl_rj, 0);
                s_ls_cl_in_floor = (uint32_t)t;
                s_nb_client_sent = 0;
                TD5_LOG_I(NET_LOG, "lockstep: rejoin: replayed to round %u, my input from round %u "
                          "(takeover; input delay %d)", (unsigned)cur, (unsigned)t, s_ls_delay);
            } else {
                if (!ls_store_get(cur, &rec)) {
                    if (s_client_last_host_ms &&
                        ls_since(now, s_client_last_host_ms) > (uint32_t)net_ls_drop_ms()) {
                        TD5_LOG_W(NET_LOG, "lockstep: rejoin: host silent for %u ms at round %u -> connection lost",
                                  (unsigned)ls_since(now, s_client_last_host_ms), (unsigned)cur);
                        s_connection_lost = 1;
                        return -1;
                    }
                    return 0;
                }
                if (!s_cl_rj_t0) s_cl_rj_t0 = now;
                goto consume;
            }
        }
        if (!s_nb_client_sent) {
            uint32_t ir = cur + (uint32_t)s_ls_delay, f, k;
            if (s_local_slot >= 0 && s_local_slot < TD5_NET_MAX_PLAYERS)
                ls_in_put(s_local_slot, ir, control_bits[s_local_slot]);
            memset(&s_ls_client_frame, 0, sizeof(s_ls_client_frame));
            s_ls_client_frame.msg_type = TD5_DXPFRAME;
            s_ls_client_frame.sync_sequence = cur;
            s_ls_client_frame.action = (uint32_t)s_ls_action_req;   /* [round F FA] until it comes back */
            /* [round G GB item 3] every input not yet confirmed by a broadcast:
             * rounds cur .. cur + delay (the earlier ones are in the merged frames) */
            f = cur > s_ls_cl_in_floor ? cur : s_ls_cl_in_floor;
            if (ir + 1u > f + TD5_NETFRAME_IN_MAX) f = ir + 1u - TD5_NETFRAME_IN_MAX;
            s_ls_client_frame.in_first = f;
            s_ls_client_frame.in_count = (ir >= f) ? ir - f + 1u : 0u;
            for (k = 0; k < s_ls_client_frame.in_count; k++) {
                uint32_t b = 0;
                if (s_local_slot >= 0 && s_local_slot < TD5_NET_MAX_PLAYERS)
                    ls_in_get(s_local_slot, f + k, &b);
                s_ls_client_frame.in_bits[k] = b;
            }
            if (s_local_slot >= 0 && s_local_slot < TD5_NET_MAX_PLAYERS)
                s_ls_client_frame.control_bits[s_local_slot] = control_bits[s_local_slot];
            s_waiting_for_frame_ack = 1;
            if (s_transport_send)
                s_transport_send(0, &s_ls_client_frame, FRAME_MSG_SIZE);   /* 0 = the host */
            s_nb_client_sent = 1;
            s_ls_round_start_ms = now;
            s_ls_client_last_send_ms = now;
            s_ls_round_resent = 0;
        }
        if (!ls_store_get(cur, &rec)) {
            /* Pending. The host gone silent -> give up; else re-send on the timer. */
            if (s_client_last_host_ms &&
                ls_since(now, s_client_last_host_ms) > (uint32_t)net_ls_drop_ms()) {
                TD5_LOG_W(NET_LOG, "lockstep: host silent for %u ms at round %u -> connection lost",
                          (unsigned)ls_since(now, s_client_last_host_ms), (unsigned)cur);
                s_connection_lost = 1;
                return -1;
            }
            if (ls_since(now, s_ls_client_last_send_ms) >= (uint32_t)ls_client_rto_ms()) {
                TD5_NetFrame again = s_ls_client_frame;
                again.flags |= TD5_NETFRAME_F_RESEND;
                if (s_transport_send)
                    s_transport_send(0, &again, FRAME_MSG_SIZE);
                s_ls_client_last_send_ms = now;
                s_ls_stats.resends++;
                s_ls_round_resent = 1;
            }
            return 0;
        }
        if (!s_ls_round_resent && s_ls_stats.rounds > 0 && s_ls_round_start_ms) {
            int sample = (int)ls_since(now, s_ls_round_start_ms);
            if (!s_ls_srtt_ms) {
                s_ls_srtt_ms = sample > 0 ? sample : 1;
                s_ls_rttvar_ms = sample / 2;
            } else {
                int d = sample - s_ls_srtt_ms;
                s_ls_rttvar_ms += ((d < 0 ? -d : d) - s_ls_rttvar_ms) / 4;
                s_ls_srtt_ms += d / 8;
                if (s_ls_srtt_ms < 1) s_ls_srtt_ms = 1;
            }
        }
    consume:
        s_waiting_for_frame_ack = 0;
        s_nb_client_sent = 0;
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
            control_bits[i] = rec.bits[i];
        *frame_dt = rec.dt;
        s_ls_applied_dropped = rec.dropped;
        s_ls_applied_rejoin  = rec.rejoin_mask;
        s_ls_round_action = (int)rec.action;
        s_ls_round_action_arg = rec.action_arg;
        if (s_ls_round_action) InterlockedExchange(&s_ls_action_req, 0);   /* delivered */
        MemoryBarrier();
        s_sync_sequence = cur + 1u;
        ls_round_done();
        return 1;
    }

    if (!s_nb_client_sent) {
        TD5_NetFrame send_frame;
        uint32_t host_id = 0;
        memset(&send_frame, 0, sizeof(send_frame));
        send_frame.msg_type = TD5_DXPFRAME;
        if (s_local_slot >= 0 && s_local_slot < TD5_NET_MAX_PLAYERS)
            send_frame.control_bits[s_local_slot] = control_bits[s_local_slot];
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
            if (s_roster[i].active && i != s_local_slot) { host_id = s_roster[i].id; break; }
        /* Arm BEFORE sending (low-latency-link deadlock fix, same as blocking). */
        s_waiting_for_frame_ack = 1;
        ResetEvent(s_evt_frame_ack);
        if (s_transport_send)
            s_transport_send(host_id, &send_frame, FRAME_MSG_SIZE);
        s_nb_client_sent = 1;
    }
    /* Poll (timeout 0) for the host's broadcast instead of blocking. */
    r = WaitForSingleObject(s_evt_frame_ack, 0);
    if (r != WAIT_OBJECT_0) {
        if (s_connection_lost)
            return -1;
        return 0;   /* pending */
    }
    s_waiting_for_frame_ack = 0;
    s_nb_client_sent = 0;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        control_bits[i] = s_player_sync_table[i];
    *frame_dt = s_received_frame_dt;
    return 1;
}

/* ========================================================================
 * Public API: Session Browser
 * ======================================================================== */

/**
 * Enumerate available connection (transport) providers.
 * Mirrors DXPlay::ConnectionEnumerate().
 * Returns the number of available providers.
 */
int td5_net_enumerate_connections(void)
{
    /* In the source port, we offer a single connection type
       (the configured transport backend). Future: enumerate ENet, LAN, etc. */
    s_connection_count = 1; /* At minimum, the default transport */

    TD5_LOG_I(NET_LOG, "Enumerated %d connection(s)", s_connection_count);
    return s_connection_count;
}

/**
 * Select a connection provider.
 * Mirrors DXPlay::ConnectionPick().
 * Starts periodic session enumeration (3-second timer in original).
 */
int td5_net_pick_connection(int index)
{
    if (index < 0 || index >= s_connection_count) {
        TD5_LOG_E(NET_LOG, "Invalid connection index %d", index);
        return 0;
    }

    s_selected_connection = index;

    /* Start session enumeration */
    td5_net_enumerate_sessions();

    TD5_LOG_I(NET_LOG, "Connection %d picked, session enum started", index);
    return 1;
}

/**
 * Enumerate available sessions on the selected connection.
 * Mirrors DXPlay::EnumerateSessions().
 * Caches results: GUIDs at stride 0x10, names at stride 0x3C.
 * Returns count of discovered sessions.
 */
int td5_net_enumerate_sessions(void)
{
    /* [PERF 2026-06-06] Do NOT zero s_enum_session_count here: the WS2 transport is
     * now non-blocking + INCREMENTAL and owns the accumulator across frames (it
     * resets on a fresh discovery window / >1.5s idle). Zeroing every call would
     * wipe the partial results between frames. The transport returns the current
     * count; callers poll this each frame while the LAN browser is open. */
    if (s_transport_enum) {
        s_enum_session_count = s_transport_enum();
        if (s_enum_session_count > MAX_ENUM_SESSIONS)
            s_enum_session_count = MAX_ENUM_SESSIONS;
    } else {
        s_enum_session_count = 0;
    }

    TD5_LOG_D(NET_LOG, "Enumerated %d session(s)", s_enum_session_count);
    return s_enum_session_count;
}

/* ========================================================================
 * Public API: Messaging
 * ======================================================================== */

/**
 * Send a message of given DXPTYPE.
 * Mirrors DXPlay::SendMessageA().
 *
 * Dispatches outbound messages by type:
 *   - Type 0 (FRAME): handled internally by HandlePad{Host,Client}
 *   - Type 1 (DATA): broadcast to all (DPID=0)
 *   - Type 2 (CHAT): broadcast to all
 *   - Type 3 (DATA_TARGETED): broadcast to all
 *   - Type 4 (START): targeted to each active slot
 *   - Type 5 (ACK_REQ): targeted to each active client
 *   - Type 8 (ROSTER): broadcast to all
 *   - Type 9 (DISCONNECT): targeted to specific player
 *   - Type 10 (RESYNCREQ): targeted to each active client (sets up ack counters)
 */
/* ========================================================================
 * S31 -- race-config replication API
 * ======================================================================== */

/** Record this machine's car/paint pick; clients also announce it to the
 *  host over the control channel. Called on every lobby entry (including
 *  the return from CHANGE CAR). */
void td5_net_set_local_car(int car_index, int paint_index, int td6_color,
                           int td6_color2, int td6_pattern)
{
    TD5_LOG_I(NET_LOG, "local car announce: slot %d car %d paint %d color %06X color2 %06X pat %d",
              s_local_slot, car_index, paint_index, (unsigned)td6_color & 0xFFFFFFu,
              (unsigned)td6_color2 & 0xFFFFFFu, td6_pattern);
    if (s_local_slot >= 0 && s_local_slot < TD5_NET_MAX_PLAYERS) {
        s_slot_car[s_local_slot]        = car_index;
        s_slot_paint[s_local_slot]      = paint_index;
        s_slot_td6_color[s_local_slot]  = td6_color;
        s_slot_td6_color2[s_local_slot] = td6_color2;
        s_slot_td6_pattern[s_local_slot]= td6_pattern;
    }
    if (!s_is_host && s_ws2_socket != INVALID_SOCKET && s_local_slot >= 0) {
        CarInfoMsg msg;
        memset(&msg, 0, sizeof(msg));
        msg.magic       = WS2_DISCOVERY_MAGIC;
        msg.disc_type   = WS2_DISC_CAR_INFO;
        msg.slot        = (uint32_t)s_local_slot;
        msg.car         = car_index;
        msg.paint       = paint_index;
        msg.td6_color   = td6_color;
        msg.td6_color2  = td6_color2;
        msg.td6_pattern = td6_pattern;
        sendto(s_ws2_socket, (const char *)&msg, (int)sizeof(msg), 0,
               (const struct sockaddr *)&s_ws2_host_addr,
               (int)sizeof(s_ws2_host_addr));
    }
}

/** The latest announced TD6 body colour for a slot (-1 = none chosen). */
/* [round F FA item 3] Race-frozen nickname: the DXPSTART copy while a race
 * runs (identical on every peer), else the lobby roster. */
const char *td5_net_get_race_slot_name(int slot)
{
    if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS) return "";
    if (s_race_config_valid && s_race_config.proto_version == (uint32_t)TD5_NET_PROTO_VERSION &&
        s_race_config.names[slot][0])
        return s_race_config.names[slot];
    return td5_net_get_slot_name(slot);
}

uint32_t td5_net_get_slot_display_rgb(int slot)
{
    static const uint32_t k_slot_rgb[TD5_NET_MAX_PLAYERS] = {
        0xE03030u, 0x3070E0u, 0x30B040u, 0xE0C020u, 0xA040D0u, 0xF08020u
    };
    int32_t c;
    if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS) return 0xB0B0B0u;
    c = s_active && s_race_config_valid ? s_race_config.td6_color[slot] : s_slot_td6_color[slot];
    if (c < 0 || (uint32_t)c == 0x00FFFFFFu) return k_slot_rgb[slot];
    return (uint32_t)c & 0x00FFFFFFu;
}

int td5_net_get_slot_td6_color(int slot)
{
    if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS)
        return -1;
    return s_slot_td6_color[slot];
}

/** The latest announced TD6 SECONDARY colour for a slot (-1 = solid). */
int td5_net_get_slot_td6_color2(int slot)
{
    if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS)
        return -1;
    return s_slot_td6_color2[slot];
}

/** The latest announced TD6 paint PATTERN for a slot (0=SOLID..3=SPLIT). */
int td5_net_get_slot_td6_pattern(int slot)
{
    if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS)
        return 0;
    return s_slot_td6_pattern[slot];
}

/** Host: the latest announced car/paint for a slot (-1 car = none yet). */
int td5_net_get_slot_car(int slot, int *car_index, int *paint_index)
{
    if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS) return 0;
    if (car_index)   *car_index   = s_slot_car[slot];
    if (paint_index) *paint_index = s_slot_paint[slot];
    return 1;
}

/** The armed race config (host: as broadcast; client: as received). */
int td5_net_get_race_config(TD5_NetRaceConfig *out)
{
    /* [SEC 2026-06-15] Seqlock read: retry until we capture a snapshot taken
     * outside any writer's update window (even sequence, unchanged across the
     * copy). The config changes at most once per race, so this almost never
     * spins; the bounded loop just guarantees forward progress. */
    int tries;
    for (tries = 0; tries < 1000; tries++) {
        LONG s1 = InterlockedCompareExchange(&s_race_config_seq, 0, 0);
        TD5_NetRaceConfig tmp;
        int  valid;
        LONG s2;
        if (s1 & 1)
            continue;                       /* writer mid-update */
        valid = s_race_config_valid;
        tmp   = s_race_config;              /* struct snapshot */
        s2    = InterlockedCompareExchange(&s_race_config_seq, 0, 0);
        if (s1 == s2) {                     /* no write straddled the copy */
            if (!valid) return 0;
            if (out) *out = tmp;
            return 1;
        }
    }
    /* Pathological contention fallback (effectively unreachable). */
    if (!s_race_config_valid) return 0;
    if (out) *out = s_race_config;
    return 1;
}

/* [round G GB item 3] Input delay for the race about to start, in lockstep
 * rounds (33.3 ms each). With no delay every round waits one full round trip
 * to the host, which keeps 30 Hz only while that trip is short: D = 0 up to a
 * 23 ms round trip (LAN, unchanged), else the rounds needed to cover the worst
 * client's round trip + 10 ms of jitter, minus the one round the sim already
 * absorbs: ceil((rtt + 10) / 33.3) - 1, clamped to 0..6. The worst of each
 * client's last 4 lobby pings and its DXPSTART -> ACK round trip counts, so the
 * pick is re-measured at every race start. TD5RE_NET_INPUT_DELAY=0..6 on the host forces it (-1 = auto). */
static int net_pick_input_delay(void)
{
    int forced = td5_env_int("TD5RE_NET_INPUT_DELAY", -1, -1, 6);
    int i, k, worst = 0, worst_slot = -1, d;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        if (i == s_local_slot || !s_roster[i].active) continue;
        for (k = 0; k < 4; k++) {
            int v = (s_slot_rtt_n[i] > (unsigned)k) ? s_slot_rtt_hist[i][k] : -1;
            if (v > worst) { worst = v; worst_slot = i; }
        }
        if (s_slot_latency[i] > worst) { worst = s_slot_latency[i]; worst_slot = i; }
        if (s_slot_start_rtt[i] > worst) { worst = s_slot_start_rtt[i]; worst_slot = i; }
    }
    d = ((worst + 10) * 3 + 99) / 100;    /* ceil((rtt + 10) / 33.3) */
    d = (worst <= 23) ? 0 : d - 1;
    if (d < 0) d = 0;
    if (d > 6) d = 6;
    if (forced >= 0) d = forced;
    TD5_LOG_I(NET_LOG, "input delay: %d round(s) (%s; worst round trip %d ms, slot %d; lobby pings + race start)",
              d, forced >= 0 ? "forced by TD5RE_NET_INPUT_DELAY" : "auto", worst, worst_slot);
    return d;
}

int td5_net_send(TD5_NetMsgType type, const void *data, int size)
{
    uint8_t buf[NET_MAX_DATAGRAM];
    int total_size;
    int i;

    if (!s_transport_send)
        return 0;

    /* Build wire message: prepend type DWORD */
    if (size + 4 > (int)sizeof(buf)) {
        TD5_LOG_E(NET_LOG, "Send message too large: type=%d size=%d", type, size);
        return 0;
    }

    memcpy(buf, &type, 4);
    if (data && size > 0)
        memcpy(buf + 4, data, (size_t)size);
    total_size = size + 4;

    switch (type) {
    case TD5_DXPFRAME:
        /* Frame messages are sent by the per-frame sync functions, not here */
        TD5_LOG_W(NET_LOG, "Use handle_host/client_frame for DXPFRAME, not send()");
        return 0;

    case TD5_DXPDATA:
    case TD5_DXPDATA_TARGETED: {
        /* Wire layout [4B type][4B payload_size][N payload] -- handle_data /
         * handle_data_targeted read the size dword at +4 and the payload at
         * +8. td5_net_send used to omit the size field, so receivers parsed
         * the first 4 payload bytes as the length and surfaced the REMAINDER
         * as the message: the lobby kick (payload[0]=0x12) arrived as zeros
         * and was silently dropped. */
        uint8_t wire[RING_ENTRY_SIZE];
        uint32_t psz = (uint32_t)size;
        if (size + 8 > (int)sizeof(wire)) {
            TD5_LOG_E(NET_LOG, "Send message too large: type=%d size=%d", type, size);
            return 0;
        }
        memcpy(wire, &type, 4);
        memcpy(wire + 4, &psz, 4);
        if (data && size > 0)
            memcpy(wire + 8, data, (size_t)size);
        s_transport_send(0, wire, size + 8);
        break;
    }
    case TD5_DXPCHAT:
        /* Broadcast to all ([4B type][string] -- handle_chat reads at +4) */
        s_transport_send(0, buf, total_size);
        break;

    case TD5_DXPSTART:
        /* Host sends START to each active client, DISCONNECT to inactive */
        if (!s_is_host) return 0;
        s_pending_ack_count = 0;
        s_expected_ack_count = 0;
        /* S31: archive the race config we are about to broadcast so the
         * host's own launch path reads the exact bytes the clients get. */
        if (data && size >= (int)sizeof(TD5_NetRaceConfig)) {
            /* [round G GB item 3] the input delay is decided when every client has
             * ACKed (one more round-trip sample) and rides START_CONFIRM */
            int32_t d = 0;
            memcpy(buf + 4 + offsetof(TD5_NetRaceConfig, input_delay), &d, sizeof(d));
            memset(s_slot_start_rtt, 0, sizeof(s_slot_start_rtt));
            race_config_publish(buf + 4);
        }
        {
            uint32_t unacked = 0;
            for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
                if (i == s_local_slot) continue;
                if (s_roster[i].active) {
                    /* S31: the full payload (race config) rides with the START */
                    s_transport_send(s_roster[i].id, buf, total_size);
                    s_pending_ack_count++;
                    s_expected_ack_count++;
                    unacked |= 1u << i;
                }
            }
            /* [round F FA] keep the packet; the worker re-sends it to every
             * client that has not ACKed it yet (ls_worker_service). */
            if (total_size <= (int)sizeof(s_ls_start_pkt)) {
                memcpy(s_ls_start_pkt, buf, (size_t)total_size);
                s_ls_start_len = total_size;
            }
            s_ls_start_last_ms = ls_now();
            s_ls_start_resends = 0;
            InterlockedExchange(&s_ls_start_unacked, (LONG)unacked);
        }
        break;

    case TD5_DXPACK_REQUEST:
        /* Host -> each active client */
        if (!s_is_host) return 0;
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            if (i == s_local_slot) continue;
            if (!s_roster[i].active) continue;
            s_transport_send(s_roster[i].id, buf, total_size);
        }
        break;

    case TD5_DXPACK_REPLY:
        /* Client -> host */
        if (s_is_host) return 0;
        {
            uint32_t host_id = 0;
            for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
                if (s_roster[i].active && i != s_local_slot) {
                    host_id = s_roster[i].id;
                    break;
                }
            }
            s_transport_send(host_id, buf, total_size);
        }
        break;

    case TD5_DXPSTART_CONFIRM:
    case TD5_DXPROSTER:
        /* Broadcast */
        s_transport_send(0, buf, total_size);
        break;

    case TD5_DXPDISCONNECT:
        /* Targeted -- data contains target info or broadcast */
        s_transport_send(0, buf, total_size);
        break;

    case TD5_DXPRESYNCREQ:
        /* Host -> each active client; set up ack counters */
        if (!s_is_host) return 0;
        s_pending_ack_count = 0;
        s_expected_ack_count = 0;
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            if (i == s_local_slot) continue;
            if (!s_roster[i].active) continue;
            s_pending_ack_count++;
            s_expected_ack_count++;
            s_transport_send(s_roster[i].id, buf, total_size);
        }
        if (s_expected_ack_count == 0)
            s_connection_lost = 1;
        break;

    case TD5_DXPRESYNC:
        /* Client -> host */
        {
            uint32_t host_id = 0;
            for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
                if (s_roster[i].active && i != s_local_slot) {
                    host_id = s_roster[i].id;
                    break;
                }
            }
            s_transport_send(host_id, buf, total_size);
        }
        break;

    case TD5_DXPRESYNCACK:
        /* Host -> each active client */
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            if (i == s_local_slot) continue;
            if (!s_roster[i].active) continue;
            s_transport_send(s_roster[i].id, buf, total_size);
        }
        break;

    default:
        TD5_LOG_W(NET_LOG, "Unknown send type %d", type);
        return 0;
    }

    return 1;
}

/**
 * Dequeue a received message from the 16-entry ring buffer.
 * Mirrors DXPlay::ReceiveMessage().
 *
 * Returns 1 if a message was dequeued, 0 if the ring is empty.
 * The data pointer is valid until the next receive call.
 */
int td5_net_receive(TD5_NetMsgType *type, void **data, int *size)
{
    uint32_t raw_type;

    if (!ring_pop(&raw_type, data, size))
        return 0;

    if (type)
        *type = (TD5_NetMsgType)raw_type;

    return 1;
}

/* ========================================================================
 * Public API: State Query
 * ======================================================================== */

int td5_net_is_host(void)
{
    return s_is_host;
}

int td5_net_get_player_count(void)
{
    return s_player_count;
}

int td5_net_is_active(void)
{
    return s_active;
}

/* [S31] Race over: drop the lockstep-active latch + per-frame sync state.
 * Without this, td5_net_is_active() stayed TRUE after a race, and the lobby's
 * client auto-launch ("DXPSTART rendezvous active") fired the instant anyone
 * re-entered or joined the lobby -- the race re-started immediately. */
void td5_net_race_done(void)
{
    int i;
    if (!s_active)
        return;
    td5_net_log_stats("race_done");
    if (s_is_host) {   /* [round G GB] a replay the race end cut short: keep that player, tell it */
        uint32_t over = 0;
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
            if (s_ls_rj_state[i] < RJ_STARTING) continue;
            over |= 1u << i;
            InterlockedAnd(&s_ls_leave_deferred, ~(LONG)(1u << i));   /* it is here: stays in the lobby */
            InterlockedAnd(&s_ls_dropped, ~(LONG)(1u << i));         /* lobby broadcasts reach it again */
            InterlockedExchange(&s_ls_rj_state[i], RJ_NONE);
            TD5_LOG_I(NET_LOG, "lockstep: the race ended while slot %d (%s) replayed it: it comes back to the lobby",
                      i, s_roster[i].name);
        }
        InterlockedExchange(&s_ls_rj_over_mask, (LONG)over);
        for (i = 0; i < TD5_NET_MAX_PLAYERS && s_transport_send; i++)
            if (over & (1u << i)) {
                uint32_t hdr[6] = { TD5_DXPHIST, 0, 0, 0, LS_HIST_RACE_OVER, 0 };
                hdr[3] = s_sync_sequence;
                s_transport_send(s_roster[i].id, hdr, (int)sizeof(hdr));
            }
    }
    s_active = 0;
    /* [round F FA] reliable mode keeps the round counter: a peer that missed the
     * last merged round (e.g. the one carrying BACK TO LOBBY) keeps re-sending its
     * input and the worker answers it from the history, which needs r < this.
     * The next race start resets it (START_CONFIRM / last ACK). */
    if (!net_ls_reliable()) s_sync_sequence = 0;
    /* [round G GB item 1] the next race's InitRace reads the drop mask to hand
     * dropped slots to the AI (restarts); a finished race leaves none behind */
    s_ls_applied_dropped = 0;
    s_ls_applied_rejoin = 0;
    InterlockedExchange(&s_cl_rj, 0);   /* [round G GB] a rejoin ends with the race */
    s_waiting_for_frame_ack = 0;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        s_player_sync_received[i] = 0;
    TD5_LOG_I(NET_LOG, "Race done: lockstep sync deactivated");
}
int td5_net_local_slot(void)
{
    return s_local_slot;
}

int td5_net_is_slot_active(int slot)
{
    if (slot < 0 || slot >= TD5_NET_MAX_PLAYERS)
        return 0;
    return s_roster[slot].active ? 1 : 0;
}

int td5_net_is_connection_lost(void)
{
    return s_connection_lost;
}

/* [ITEM 3 2026-06-16] Milliseconds since the client last heard from the host
 * (host ping + roster-info keepalive run at 1 Hz in the lobby). Returns -1 if
 * inapplicable (we are the host, not a client, or no host packet seen yet) so
 * the lobby watchdog only arms after the link is genuinely established. */
int td5_net_lobby_host_silence_ms(void)
{
    if (s_is_host || !s_is_client || s_client_last_host_ms == 0)
        return -1;
    return (int)(td5_plat_time_ms() - s_client_last_host_ms);
}

/* [2026-06-16] Re-baseline the host-keepalive clock to "now" (clients only).
 * Called when the client (re)enters the lobby so a long detour through a
 * sub-screen (Change Car / Select Track) does not carry STALE silence that
 * instantly trips the watchdog -- the host gets a fresh window to prove it is
 * alive (a real keepalive lands within ~1 s; a genuinely dead host still trips
 * after the threshold). No-op for the host / before the first host packet. */
void td5_net_lobby_touch_host_clock(void)
{
    if (s_is_host || !s_is_client || s_client_last_host_ms == 0)
        return;
    {
        uint32_t now = td5_plat_time_ms();
        if (now == 0) now = 1;
        s_client_last_host_ms = now;
    }
}

int td5_net_get_enum_session_count(void)
{
    return s_enum_session_count;
}

const char *td5_net_get_enum_session_name(int index)
{
    if (index < 0 || index >= s_enum_session_count)
        return "";
    return s_enum_sessions[index].name;
}

int td5_net_get_enum_session_info(int index, int *player_count, int *max_players)
{
    if (index < 0 || index >= s_enum_session_count)
        return 0;
    if (player_count) *player_count = s_enum_sessions[index].player_count;
    if (max_players)  *max_players  = s_enum_sessions[index].max_players;
    return 1;
}
