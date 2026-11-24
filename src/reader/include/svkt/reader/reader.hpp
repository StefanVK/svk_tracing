// SVKT reader library - umbrella header and usage guide.
//
// Link target: svkt::reader (static library; C++20; no GUI dependency).
//
// ---------------------------------------------------------------------------------------------------------------
// Typical viewer loop
// ---------------------------------------------------------------------------------------------------------------
//   using namespace svkt::reader;
//   TraceModel model;                                   // single-threaded: use it on the UI thread only
//   model.add_file("capture.svkt");                     // ingested incrementally by ingest()
//   auto conn = std::make_shared<Connection>(ConnectionOptions{.host = "127.0.0.1", .port = 47474});
//   conn->start();                                      // network thread; never touches the model
//   model.add_connection(conn);
//
//   every frame:
//     model.ingest({.max_ms = 4.0});                    // pull queued data within a time budget
//     int64_t t0 = view_begin_timeline, t1 = view_end_timeline;   // the shared time axis (consumer monotonic)
//     int64_t ns_per_px = (t1 - t0) / width_px;
//     for (auto& sp : model.streams()) {                // process groups
//       const Stream& s = *sp;
//       int64_t l0 = s.to_local(t0), l1 = s.to_local(t1);           // per-stream offset applied at query time
//       for (uint32_t ti : s.tracks()) {
//         const Track& t = model.track(ti);
//         for (size_t d = 0; d < t.lanes().size(); ++d)            // one row per depth
//           t.lanes()[d].for_each_lod(l0, l1, ns_per_px, [&](const LodItem& it) {
//             // it.count == 1: draw it.zone (model.zone_name / zone_color / payload for the tooltip)
//             // it.count  > 1: draw a collapsed block [it.begin, it.end] ("N zones")
//             // x = s.to_timeline(it.begin) mapped to pixels
//           });
//         for (const ZoneLane& ov : t.overflow_lanes()) ...         // extra rows (overlaps, CROSS_CONTEXT)
//         for (const Zone& oz : t.open_zones()) ...                 // draw to model.timeline_now()
//         t.instants().for_each_cluster(l0, l1, ns_per_px, ...);   // instant markers
//         t.dropped(), t.tier_coverage()                            // drop / tier shading per track
//       }
//       s.evicted_before(), s.evicted_low_before(), s.evicted_low_level()   // memory-budget shading (all rows)
//       for (const CounterSeries& c : s.counters()) c.for_each_lod(l0, l1, ns_per_px, ...);
//       for (const FrameSet& f : s.frame_sets()) f.marks.for_each_cluster(l0, l1, ns_per_px, ...);
//       s.messages().for_range(l0, l1, ...);                        // message log (model.message_text)
//     }
//
//   Hover / selection: ZoneRef ref = model.make_ref(track, lane, zone);  model.resolve(ref) later.
//                      model.zone_at(track, t_local) finds the innermost zone at a time.
//   Flows:             model.zone_flows(ref) -> ids; model.flow_chain(id) -> points with timeline times and
//                      bound zones (also across streams); model.flows_in_range(t0, t1) for "all flows in view".
//   Statistics:        model.range_statistics(t0, t1, StatsOptions{...}) keyed by name text.
//   Alignment:         Stream::alignment (method/offset/approximate), model.set_user_offset(stream, ns),
//                      model.apply_alignment_refinement(stream), model.take_log() for alignment/connection logs.
//   Save session:      save_svkt(model, path) (all streams + StreamAlignment/TimeOffset).
//   Export:            ChromeJsonExporter(model).write(path).
//   Producer requests: conn->save_request(proto::SaveFormat::Native, "tag"), conn->set_stream_level(level),
//                      conn->take_responses(); conn->status() for the sources panel (state, queue fill, pongs...).
//   Discovery:         Discovery d; d.start(); d.producers() (thread-safe snapshot).
//   Memory budget:     ModelOptions::memory_budget_bytes / model.set_memory_budget() (enforced while live).
#pragma once

#include <svkt/reader/clock.hpp>
#include <svkt/reader/connection.hpp>
#include <svkt/reader/decoder.hpp>
#include <svkt/reader/discovery.hpp>
#include <svkt/reader/export.hpp>
#include <svkt/reader/file.hpp>
#include <svkt/reader/model.hpp>
#include <svkt/reader/platform.hpp>
#include <svkt/reader/series.hpp>
