// Hook between the core library and the streaming server (DESIGN 1.7).
//
// The core calls these functions; they are implemented by the networking component
// (src/client/server.cpp, see server.hpp / streamer.hpp / discovery.hpp).
//
// Contract:
//  * server_prepare(g) is called by the first svkt::init() right after it published g, before
//    the service thread starts, and only if g.cfg.enable_server is true. Once per Global it
//    validates g.cfg.auth (an error starts no server, then or later) and builds the
//    authentication setup from it; either way it wipes the fixed credentials in g.cfg.auth (only
//    digests are kept), so they never outlive that init() call. Callers hold the init mutex.
//  * server_start(g) is called by svkt::init() after the core is fully initialized (pool,
//    tables, clocks, service thread running, recording enabled) and only if
//    g.cfg.enable_server is true. It may start its own threads (svkt-server, save worker, and
//    svkt-auth when g.cfg.auth enables authentication). Return false if the server could not be
//    started (init() still succeeds). It does what server_prepare() does if that has not run.
//    Callers hold the init mutex.
//  * server_stop() is called by svkt::shutdown() and by the atexit handler (with
//    g_process_exiting possibly set). It must not block indefinitely.
//  * server_status() is called by svkt::stats() from any thread.
//  * server_release() is called by the atexit handler of a Windows DLL (module unload) after
//    server_stop(): it frees every server instance if none of their threads can still run and
//    returns true (also when there is none); otherwise it frees nothing and returns false, and
//    the core then keeps its own state too (a server thread may still use it).
//
// Useful building blocks for the server (see their headers):
//  * snapshot.hpp  — take_snapshot() for SaveRequest / history on connect, read_open_zones,
//                    chunk pin/unpin and FIFO listing for live streaming cursors.
//  * encoder.hpp   — WireEncoder: Hello, ClockSync log, definitions, Events batching,
//                    OpenZone sets, TierCoverage, Dropped, TrackEnd.
//  * save.hpp      — save_native()/save_chrome_json() used by svkt::save / export.
#pragma once

#include <cstdint>

namespace svkt::detail {

struct Global;

struct ServerStatus {
    bool running = false;
    bool client_connected = false;
    uint16_t port = 0;
    uint64_t events_streamed = 0;
    uint64_t events_dropped_stream = 0;
    uint64_t auth_failures = 0;  // connections answered with Error{AuthFailed} since the first server start
};

void server_prepare(Global& g) noexcept;
bool server_start(Global& g);
void server_stop() noexcept;
ServerStatus server_status() noexcept;
bool server_release() noexcept;

}  // namespace svkt::detail
