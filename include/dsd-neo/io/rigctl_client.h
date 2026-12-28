// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_IO_RIGCTL_CLIENT_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_IO_RIGCTL_CLIENT_H_H

#include <dsd-neo/platform/sockets.h>
#include <stdint.h>

#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Open a TCP connection to @p hostname:@p portno with the rigctl receive timeout. The rigctl peer's record
 * (SetModulationKind()) starts empty for a connection on the number of a socket closed before it; a connection on
 * another number, such as the TCP audio input's own (re)connect while the rigctl socket stays open, leaves the record
 * of that open socket alone.
 */
dsd_socket_t Connect(char* hostname, int portno);

/** The longest ConnectBounded() waits for a connection: the bound rtl_tcp connects within too. */
#define DSD_CONNECT_BOUNDED_TIMEOUT_MS 10000U

/**
 * @brief Connect() within DSD_CONNECT_BOUNDED_TIMEOUT_MS, asking @p cancelled every 100 ms
 * (dsd_socket_connect_bounded()), with the same receive timeout and options (issue #634): the TCP audio input's menu
 * connect and its reconnect, which must not hold the decoder thread for the system's connect timeout.
 *
 * @p resolve 1 looks @p hostname up; 0 connects to the address the running TCP audio input's connection went to when
 * it is for this host and port (ConnectKeepTcpAudioAddress()), looking the host up only when it is not. A reconnect
 * passes 0, so a host whose resolver stalls cannot hold the decoder thread on each attempt. Decoder thread only.
 * Returns the connected socket, or DSD_INVALID_SOCKET when the lookup or the connection failed, timed out or was
 * cancelled; dsd_socket_get_error() then says how the connection failed, 0 when the lookup did. The lookup itself is the system's: it asks
 * nobody and ends when it ends.
 */
dsd_socket_t ConnectBounded(const char* hostname, int portno, int resolve, dsd_socket_cancel_fn cancelled,
                            void* context);

/**
 * @brief The TCP audio input now runs on the connection Connect() or ConnectBounded() last made, to @p hostname:@p portno
 * (issue #634): its reconnect goes back to that address (ConnectBounded() with resolve 0). Call it once the input that
 * connection serves is installed, at startup and after a switch that took it; a connection that is not kept (a switch
 * that failed, a rigctl connection) leaves the address the running input's reconnect uses alone. Decoder thread only.
 */
void ConnectKeepTcpAudioAddress(const char* hostname, int portno);
/**
 * @brief The frequency the peer on @p sockfd reads back ("f"), 0 when unknown. A reading other than the one the peer
 * last confirmed on that socket forgets that confirmation (the peer moved), so the next request for it is sent.
 */
long int GetCurrentFreq(dsd_socket_t sockfd);
bool SetFreq(dsd_socket_t sockfd, long int freq);
/**
 * @brief The frequency the peer on @p sockfd last confirmed (a complete "RPRT 0"), or 0 when it is not known: nothing
 * confirmed on the connection yet, or a frequency request since got no complete numeric RPRT (lost, garbled, cut
 * short), after which the peer may have moved (issue #834). A complete refusal leaves the frequency known. A tune leg
 * whose request failed takes this as dsd_opts::rigctl_sent_freq_hz, so an unknown frequency counts as a move.
 */
uint32_t RigctlConfirmedFreq(dsd_socket_t sockfd);
/**
 * @brief How many frequency requests have gone out to a rigctl peer and were not refused, on any connection: each
 * moved the peer, or may have (no complete reply). A send that put nothing on the wire counts nothing when it failed
 * for a moment only (interrupted, buffer full, timed out); one that lost the connection, or failed otherwise, counts as
 * a move and forgets the frequency the peer confirmed. A request for the frequency the peer last confirmed sends nothing
 * and counts nothing. Any leg that tunes the peer (a trunk or scan tune, a manual tune, the legacy direct return to
 * the control channel) counts here, so a reader that kept the count can tell the peer moved since, even back to the
 * same frequency.
 */
uint64_t RigctlFrequencyMoves(void);
bool SetModulation(dsd_socket_t sockfd, int bandwidth);
/**
 * @brief Ask the rigctl peer to demodulate @p kind (dsd_analog_demod: DSD_ANALOG_DEMOD_FM or DSD_ANALOG_DEMOD_AM) at
 * passband @p bandwidth Hz (issue #526).
 *
 * FM sends "M NFM <bandwidth>", then "M FM <bandwidth>" if the peer refuses that token (SetModulation() is this call
 * for FM); AM sends "M AM <bandwidth>". Each socket caches the demodulator and passband its peer last accepted, keyed
 * on both, and a request for what the peer runs skips the I/O. An FM @p bandwidth of 0 asks for the peer's own
 * passband: it is sent only to undo a request this client made on the socket (an AM scan row's demodulator, or a
 * passband a row or the session set), and nothing is sent on a socket nothing was asked of, whose peer keeps its own
 * settings, or where the peer last accepted FM at its own passband, a reconnect since or not: there is nothing of this
 * client's to undo. It sends the passband SetScanRowModulation() read from the peer before this client changed it,
 * since SDR++ and GQRX take a passband of 0 as "unchanged"; only where the peer could not say, or the reading was
 * retired, is it sent as 0 (Hamlib's normal passband). Where that reading serves the session's passband (one a scan's
 * restore kept, RestoreScanModulation() with session_passband, or one asked for off a scan,
 * RigctlMarkSessionPassband(); issue #621), the peer accepting it back retires it, never to be sent again: the next
 * change reads the peer's own passband again, which the operator may have changed meanwhile. Within a scan a reading
 * serves the whole scan. Returns false when the peer refuses the request or the I/O fails. After a
 * refusal the cache keeps what the peer last accepted, so the same request asks again. After an I/O failure the request
 * may have reached the peer, so what it runs is not known: the next request on the socket is sent whatever it asks for,
 * the FM undo included, and a request for the other demodulator than the one the peer last accepted leaves that not
 * known either (DSD_RIGCTL_KIND_UNKNOWN). Connect() starts the cache of a new connection on a closed socket's number
 * empty, and RigctlRebindPeer() hands a reconnect what the socket it replaces knew.
 */
bool SetModulationKind(dsd_socket_t sockfd, int kind, int bandwidth);

/** CachedModulationKind() of a peer that may run either demodulator: a request for the other one lost its reply. */
#define DSD_RIGCTL_KIND_UNKNOWN (-1)

/**
 * @brief The demodulator (dsd_analog_demod) the rigctl peer on @p sockfd runs as far as this client knows (issue #526),
 * without I/O: the last one the peer accepted from SetModulationKind() or a scan call, which a refused request leaves
 * in force, as does a lost reply to a request for that same demodulator. DSD_RIGCTL_KIND_UNKNOWN after a lost reply to
 * a request for the other one, until the peer accepts a request again. DSD_ANALOG_DEMOD_FM on a socket nothing was
 * asked of.
 *
 * A scan tune on audio input that asks for FM best-effort (-B, or the peer's own passband) reads it after a refusal: a
 * peer still on the AM an am row put it on, or one that may be, would give the row being tuned the wrong demodulator,
 * so that tune fails instead.
 */
int CachedModulationKind(dsd_socket_t sockfd);

/** What the rigctl peer on a socket runs as far as this client knows (issue #526), for RevertModulation(). */
typedef struct {
    int kind;      /**< dsd_analog_demod, or DSD_RIGCTL_KIND_UNKNOWN. */
    int bandwidth; /**< The passband in Hz; 0: the peer's own; INT_MIN: not known. */
} dsd_rigctl_modulation;

/** @brief What the rigctl peer on @p sockfd runs as far as this client knows, without I/O (issue #526): taken before a
 * tune's modulation request, for RevertModulation() to put back should the tune fail. */
dsd_rigctl_modulation CachedModulation(dsd_socket_t sockfd);

/**
 * @brief Put back @p before (a CachedModulation() of @p sockfd) once a tune failed after its modulation request
 * changed what the peer runs (issue #526): the row still on air would otherwise be received through the demodulator or
 * passband of the row that could not be tuned.
 *
 * Nothing is sent when the peer runs @p before. Where @p before knew no passband (a peer nothing was asked of, or a
 * lost reply) and the peer still runs its demodulator, the passband to go back to is the peer's own, read before a row
 * changed it (the first nfm row's own passband, say): nothing is sent when none was read or the peer runs its own
 * passband again, and the cache holds it as the peer's own (0) once accepted. Otherwise the peer is asked for
 * @p before's demodulator at @p before's passband, its own passband (as SetModulationKind() sends it) for 0 or one not
 * known. Where the tune's last request was a return to the peer's own passband, putting back a passband this client
 * set undoes it, so the reading of the peer's own passband that return retired for the session (issue #621) is
 * reinstated, the other demodulator's retired with it included; a revert whose reply was lost may have stood and
 * reinstates too, one the peer refused leaves the return in force. A retired reading is held only from its return to
 * the next request sent on the socket, so a revert that undoes a later request (an am row's, say) brings nothing back,
 * and the revert consumes what is held whichever way it goes. Returns true when nothing was to be sent or the peer
 * accepted the request; false when it refused, the I/O failed, or @p before knew no demodulator to go back to.
 */
bool RevertModulation(dsd_socket_t sockfd, dsd_rigctl_modulation before);
/**
 * @brief A passband this client sets on a peer that demodulates audio input, @p bandwidth Hz (> 0): a scan row's own
 * request (issue #526: an am row's AM at its width, or an nfm row's own passband), which the scan puts back once it
 * leaves (RestoreScanModulation()), the session's (issue #621: its configured width, the AM default, or -B standing in
 * for an unset NFM width, dsd_rigctl_passband_sets_passband()), or the -B a digital mode is heard through on such
 * input (dsd_rigctl_passband_captures()).
 *
 * Before the first such request of a demodulator on the socket since the scan's last restore, or since the reading
 * taken for the session's passband was retired (the peer accepted it back, by an FM undo or RevertModulation(), or
 * refused the session's request while on its own; issue #621, RigctlMarkSessionPassband()), the peer is asked which
 * demodulator and passband it runs ("m"); a peer on the other demodulator is first switched to this one at passband 0,
 * which keeps its own, so that passband can be read too, and that other demodulator's passband is read in passing,
 * serving whatever this request serves. That read is the peer's own passband, which the FM undo and the restore send
 * back explicitly. A peer that cannot answer "m" leaves it not known for this reading, and the undo falls back to 0.
 * Then the request is sent as SetModulationKind() sends it. Returns false when the peer refuses it or the I/O fails.
 */
bool SetScanRowModulation(dsd_socket_t sockfd, int kind, int bandwidth);
/**
 * @brief Once a scan has left its rows, put back each passband a scan row changed on the socket (issue #526), then ask
 * for what the session runs, @p kind at @p bandwidth: as SetModulationKind() would, or, with @p session_passband, as
 * SetScanRowModulation() would.
 *
 * The passband of the demodulator the session does not run goes back first (a peer that keeps a passband per
 * demodulator, as SDR++ does, would otherwise keep an am row's width for AM), so the session's request comes last and
 * leaves the peer on its demodulator; FM without -B then puts back the peer's own FM passband. A passband whose read
 * failed cannot be put back. The next scan reads the peer's own passbands again, except those of a demodulator whose
 * undo the peer did not accept (refused, or its reply lost): that one may still run a row's passband, so what was read
 * of it stays for the next undo or restore to send.
 *
 * @p session_passband (issue #621) says the session's request overwrites a passband of the peer that demodulates the
 * input (dsd_rigctl_passband_captures(): its configured width, the AM default, -B standing in for an unset NFM width,
 * or the -B a digital mode is heard through on audio input). It then goes through SetScanRowModulation(), which reads
 * the peer's own passband first where no row did, and what was read of the session's demodulator stays whatever the
 * answer, serving the session, so a later return to the peer's own (SetModulationKind() at 0) sends the passband read
 * rather than 0, which SDR++ and GQRX take as "unchanged" (a peer that cannot answer "m" still gets 0). Once the peer
 * takes that passband back, the reading is retired, and the next change reads it again. Pass false for any other
 * request (FM at -B on an input the peer does not demodulate, or the peer's own passband). Returns what the session's
 * request returns.
 */
bool RestoreScanModulation(dsd_socket_t sockfd, int kind, int bandwidth, bool session_passband);
/**
 * @brief Say that the passband just asked of the peer on @p sockfd for demodulator @p kind (through
 * SetScanRowModulation()) is the session's, not a scan row's (issue #621; dsd_channel_modes_rigctl_request_is_session()
 * decides which), without I/O.
 *
 * A scan row's reading of the peer's own passband lasts the scan, whose restore resets it (issue #526). The session's
 * has no such restore, so once the peer accepts that reading back (SetModulationKind() at 0, or RevertModulation()),
 * or refuses the session's request while known to run its own passband (the last request it accepted left it on that
 * demodulator at 0, with a reading behind it, a reconnect since or not), it is retired, never to be sent again as a
 * return, and the next change reads the peer's own passband again, which the operator may have changed meanwhile; a
 * reading retired on such a refusal is not held for RevertModulation(), which only undoes a return. The reading of the
 * other demodulator that the same lookup took in passing, and that nothing of this client's holds, serves the session
 * with it and is retired with it. A scan row's change of that demodulator the peer answered
 * (SetScanRowModulation() taken, or its reply lost) makes the reading the scan's again; a row request the cache
 * already matches, or one the peer refused, leaves it. A reconnect to the same endpoint keeps it (RigctlRebindPeer()).
 * Call it after each session request, taken or not. No-op for a socket the record does not describe.
 */
void RigctlMarkSessionPassband(dsd_socket_t sockfd, int kind);
/**
 * @brief Hand a rigctl reconnect what the socket it replaces knew of its peer (issue #589), without I/O.
 *
 * Call it once Connect() returned @p new_fd while @p old_fd is still open, so the two numbers differ, then close
 * @p old_fd before anything is sent on @p new_fd (a peer may serve one client at a time). Nothing may send on either
 * socket meanwhile, or a reply to the old one would land in the new one's record: the reconnect service holds the P25
 * SM tick guard, under which the watchdog's retunes run. Without it the new socket is a peer nothing was asked of: a
 * scan whose am row left the peer on AM would send no FM undo and no restore. The frequency SetFreq() last sent is
 * forgotten too, since a later connection can get the closed socket's number back.
 *
 * - No record of @p old_fd, or none of a request that may have changed its peer (nothing it accepted, or
 *   @p old_fd is DSD_INVALID_SOCKET): the new socket is a peer nothing was asked of, as after a first Connect(), which
 *   keeps its own settings (FM at its own passband is not sent to it).
 * - @p same_endpoint (the same host and port): the new socket takes the record, so the FM undo and
 *   RestoreScanModulation() still send the peer's own passbands read before a scan row changed them, and a tune that
 *   fails still puts back what the peer last accepted (CachedModulation()). The peer may have restarted or been changed
 *   while the connection was down, so no request is taken for one it already runs until it accepts one on the new
 *   socket.
 * - Another endpoint, with the old peer possibly on AM (an am row's, or either demodulator after a lost reply): it
 *   may be the same peer under another name, so the new socket's demodulator is not known (DSD_RIGCTL_KIND_UNKNOWN,
 *   passband not known). The next FM request is sent, the peer's own passband (0) included, a best-effort tune the
 *   peer refuses fails (CachedModulationKind()), and the restore asks for FM. None of the old peer's own passbands
 *   are sent to it.
 * - Another endpoint, with the old peer on FM: a fresh record, as after a first Connect(), so a peer that refuses mode
 *   requests does not fail every best-effort tune. The same peer reached under another name keeps a row passband it
 *   still runs.
 *
 * Whatever it hands over, the record names @p new_fd afterwards, never the old socket closed next, whose number a
 * later connection (the TCP audio input's) may get back. The engine calls it with DSD_INVALID_SOCKET for @p old_fd
 * once it opens a run's first connection, so the record names that connection before the P25 watchdog starts.
 */
void RigctlRebindPeer(dsd_socket_t old_fd, dsd_socket_t new_fd, int same_endpoint);
#ifdef DSD_NEO_TEST_HOOKS
/* The socket the rigctl peer record describes (DSD_INVALID_SOCKET: none). */
dsd_socket_t dsd_rigctl_test_record_socket(void);
#endif

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_IO_RIGCTL_CLIENT_H_H */
