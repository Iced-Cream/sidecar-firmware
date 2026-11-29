# Box project bundles (generic two-box line)

One bundle per box project, `/Bundles/<name>.sidecar.zip` on the Pi's card (core 0 writes it). Scope decided
2026-11-28 (generic two-box scope, section 8 "Bundles"; port step S8n). The box's own mod (sidecar-main) starts an
export and streams the box project (kits, patterns, sounds, through sidecar-core) to the Pi; the Pi adds the
project's STORE folder, the pool samples it uses and the hashes of the blobs and web bundles it needs, and packs the
zip. An import runs the other way.

Built (host tests; no box-side mod sends the ops yet): the zip container, the manifest, the pack layout and the
import's checks (`core/bundle`); the generic bulk transfer (`core/bulk`); the Pi's pack / unpack service with its ops
(`core/bundle/service.h`); the project's STORE records and its pool samples in the bundle (below).

## Format

- **Container** (`core/bundle/zip.h`, unchanged from the old line's bundles): a plain stored ZIP any Mac or PC opens.
  No compression, no data descriptors, no ZIP64 (at most 4 GiB - 64 KiB and 65535 entries), UTF-8 names, every entry's
  data on a 4096-byte boundary (extra field 0xD935). `render()` makes any byte range from the entry list, so the same
  code writes a bundle to the card and could serve a download's ranges. The reader refuses anything else.
- **Entries** (`core/bundle/pack.h`): `manifest.json` first, then the manifest's entries in its order:
  - `box/<name>`: what the box's mod streamed over, opaque to the Pi;
  - `store/<scope>-<handle, 4 hex>.bin`: the project's STORE record files;
  - `samples/<path>`: a pool sample, `<path>` its card path under `/Samples` (one outside it, or a name already taken:
    `samples/_/<sha256, 16 hex>-<file name>`); files with the same content share one entry, all their paths listed;
  - `pool/samples.lst`: the project's pool list as the card keeps it (`<box folder>/samples/<project>.lst`, format
    `samplepool`): one row an index, `<index> <card path>`.
- **Manifest** (`core/bundle/manifest.h`): `format` `sidecar-bundle`, `version`, `min_reader`, `created`, `clock`,
  `sidecar` {version, board}, `box` {type (`rytm` `a4` `dt`, the device type folder without its dot; `digitakt`, the name before /.dt, still read), uid (DeviceUID, 8 lowercase hex), name}, `project` {id
  (the STORE project ID, 8 lowercase hex), name}, `needs` [{kind `code` or `www`, name, sha256}] (never packed: the
  import asks for any the Pi lacks), `entries` [{name, kind `box` `store` `sample` `pool`, size, sha256, paths (samples),
  format {name, version}}], `missing` (samples named but not on the card), `totals`.

## Versions

The manifest is the format registry's `bundle` row (`core/fmt/formats.cpp`): the writer writes the current version
only (3, since S8n part 3 added the `pool` entry kind; version 2 bundles are read as they are), and `read_manifest()` takes `fmt::load()`'s verdict first. A newer bundle whose `min_reader` this build
meets is read but marked read-only; one past it is refused ("made by a newer Sidecar"). Version 1 was the old line's
Rytm project bundle (slots, prints, sqp patterns): a different content with no upgrade, refused as an older version.
An entry's own format (STORE records: `store`) is checked against its registry row too; an unregistered name is
carried as it is.

## Import checks

`sniff_zip()` finds `manifest.json` in the bundle's first bytes, so the manifest is read before the central
directory. `check()` then refuses a zip whose entries are not exactly the manifest's (an extra, a missing or a reordered
entry, a size that differs, a name outside its kind's folder), and `EntryHash` matches every entry's size, CRC-32 and
SHA-256 as its bytes arrive: one wrong byte refuses the bundle before anything is written. manifest.json's own CRC (the
zip's first entry) is the unpack service's to compare with the bytes it read (the test does it).

## Pool samples (S8n part 3)

Rules taken from the old line's bundles (3a8bf7d `docs/BUNDLES.md`, "Import" and "Pool lists"), with paths in place of
the old library's hashes:
- **Export:** the asking box's pool list for the project is read from the card (it is saved on every add and drop, on
  the same core) and carried as it is; every file it names is hashed, a piece a card_poll; a file not on the card is
  listed in `missing` (its row stays in the list, so its index stays taken).
- **Import, where a sample goes:** for each of its paths, the first of: its own path (under `/Samples`, no `.` folder),
  `/Samples/Projects/<project>/<path below /Samples>`, `/Samples/Projects/<project>/<file name>`, then `<name> 2` ..
  `<name> 9` there, that is free (the sample is written there) or already holds the same content (reused, compared by
  SHA-256). Nothing is ever written over an existing file.
- **Import, the list:** written last, under the project's ID (the bundle's, or a new one when the box has records or a
  pool list under it), each row's path changed to where its sample went. The box's sounds find their samples by the
  same index once it takes that ID.
- **Streaming:** samples never sit in the 32 MB job buffer. The export renders the zip a 64 KB piece at a time into
  `<bundle>.tmp` (each sample read again from the card, its hashes checked as it goes: a file changed since it was
  hashed fails the export) and renames it when whole; the import reads the bundle by ranges, hashes every entry before
  writing anything, copies each sample to `<dest>.tmp` and renames it. The buffer holds the box stream (4 MB at most),
  the records, the list, the manifest and one piece.
- **Cancel / HELLO:** the files the job wrote go (the `.tmp`, restored samples); records and the list are written in
  the last step, so a cancelled import leaves none.
- **Not covered:** a power cut in the middle of a restore (the old line's staging folder and commit log are not
  here); content already elsewhere on the card is written again (no library to look it up); an instrument (`.sfz`)
  placed away from its own path finds members named relatively only where they moved with it.

Tests: `core/tests/test_bundle_zip.cpp`, `test_bundle_service.cpp`, `test_bundle_pool.cpp` (a pool past the job buffer) (`make -C core test`). Python's `zipfile` and `unzip -t` checks are skipped,
with a line saying so, where those tools are missing.
