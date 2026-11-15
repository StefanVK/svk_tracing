---
name: protocol-change
description: Checklist for any change to the SVKT wire protocol, event record kinds/flags, args/flows blocks, discovery packets, the .svkt file format or the Chrome JSON mapping. Use before editing protocol.hpp, record.hpp, encoder, reader decoding, python/svkt/_proto.py or _encode.py, or docs/PROTOCOL.md.
---

`docs/PROTOCOL.md` is normative; read the relevant section and §10 Versioning before changing anything.

## Versioning rules (PROTOCOL.md §10)

- Adding fields or messages is allowed within version 1 by bumping `minor_revision`.
- Changing or removing existing fields requires a new `version`. Ask the user before doing that.
- Consumers must skip unknown message types, tolerate unknown trailing bytes in known messages, and tolerate unknown track ids. Don't break these properties.
- All integers are little-endian, byte-packed, no padding.
- Internal-only records (e.g. FiberEnd, kind 0x40, `rec::kRecFiberEnd` in `src/client/record.hpp`) never go on the wire: the encoder translates them.

## Everything that must change together

1. `src/common/svkt/protocol.hpp`: shared constants (client and reader).
2. C++ client: `src/client/record.hpp` (record layout), `encoder.cpp` (wire encoding), and `save.cpp` / `snapshot.cpp` if the file format or saved records are affected.
3. Reader: `src/reader` decoding, model and Chrome JSON export; it must never crash on malformed or truncated input.
4. Python client: `python/svkt/_proto.py`, `_encode.py`, `_save.py` as applicable.
5. Independent test decoders: `tests/client/svkt_test_decoder.hpp` and `python/tests/svkt_decoder.py`.
6. `docs/PROTOCOL.md` (normative text) and `docs/DESIGN.md` if the rationale changes.

## Verify

- Full ctest (includes `reader_tests`, `reader_cli_smoke`, and the integration tests `integration_mixed_capture` (C++ and Python on one clock domain), `integration_saves`, `integration_multi_process`).
- Python suite: `cd python && python -m unittest discover -s tests` (`test_protocol`, `test_decoder`, `test_robustness`, `test_save`, `test_stream`).
- Add a test for the new field or message to both the C++ and the Python side.
