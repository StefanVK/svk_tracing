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
6. `docs/PROTOCOL.md` (normative text, including the list of minor revisions in §10) and `docs/DESIGN.md` if the rationale changes.

A new value of an existing enum (e.g. `TrackKind`) is also spelled out as a string in several places that a grep for the enum alone misses: Chrome JSON in the client (`src/client/save.cpp`), the reader (`src/reader/src/chrome_export.cpp`) and Python (`python/svkt/_save.py`), the CLI (`tools/cli/main.cpp`), and the viewer's labels, tooltips and icons (`viewer/src/`). Grep for the existing string values (`"fiber"`, `"custom"`) as well.

Bumping `minor_revision` (`kMinorRevision`, `P.MINOR_REVISION`): the expected Hello line in `tests/reader/test_decoder.cpp` (`kExpected`) hard-codes it, and `python/tests/test_protocol.py` (`test_track_kinds_and_minor_revision_match_cpp`) compares the Python constants with `protocol.hpp`; extend that test when adding constants that both sides define.

Authentication (PROTOCOL 3.3, minor revision 4): its constants (`Msg::AuthRequest` / `AuthResponse`, `ErrorCode` 4-6, `AuthMethod`, the nonce / key / signature sizes, the credential limits, `kMaxAuthResponseSize`, `kAuthContext` with its 0x00, `kAuthSignedMessageSize`) are defined in both `protocol.hpp` and `python/svkt/_proto.py`, and `test_protocol.py` compares them. The signature rule is implemented twice (Monocypher via `src/common/svkt/auth.cpp`, pure Python in `python/svkt/_ed25519.py`): both must give the verdicts of `tests/common/ed25519_vectors.txt` (regenerate with `tests/common/gen_ed25519_vectors.py`; a verdict is never edited to make one side pass). The handshake also lives in the test consumers (`tests/client/svkt_test_consumer.hpp`, `python/tests/svkt_decoder.py` `Consumer(auth=...)`), the reader's `MockProducer` (`tests/reader/mock_producer.hpp`) and the producers' error texts, which the C++ and Python producers keep identical.

## Verify

- Full ctest (includes `reader_tests`, `reader_cli_smoke`, and the integration tests `integration_mixed_capture` (C++ and Python on one clock domain), `integration_saves`, `integration_multi_process`).
- Python suite: `cd python && python -m unittest discover -s tests` (`test_protocol`, `test_decoder`, `test_robustness`, `test_save`, `test_stream`).
- Add a test for the new field or message to both the C++ and the Python side.
