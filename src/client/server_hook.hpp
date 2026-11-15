// Hook between the core library and the streaming server (DESIGN 1.7).
//
// The core calls these functions; they are implemented by the networking component
// (src/client/server.cpp, see server.hpp / streamer.hpp / discovery.hpp).
//
// Contract:
//  * server_start(g) is called by svkt::init() after the core is fully initialized (pool,
//    tables, clocks, service thread running, recording enabled) and only if
//    g.cfg.enable_server is true. It may start its own threads (svkt-server, save worker).
//    Return false if the server could not be started (init() still succeeds).
//  * server_stop() is called by svkt::shutdown() and by the atexit handler (with
//    g_process_exiting possibly set). It must not block indefinitely.
//  * server_status() is called by svkt::stats() from any thread.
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
};

bool server_start(Global& g);
void server_stop() noexcept;
ServerStatus server_status() noexcept;

}  // namespace svkt::detail
