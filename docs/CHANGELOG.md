# Changelog

Everything worth knowing about each AxiomCompress release, newest first.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).
Version numbers are four parts, `major.minor.patch.build`, explained in
[VERSIONING.md](VERSIONING.md).

Entries are condensed from the
[GitHub releases](https://github.com/Wimukthi/AxiomCompress/releases).

> **The archive format is frozen.** An archive written today opens in every
> later build. Where a release changes what Axiom writes, the entry says so.

## [Unreleased]

## [0.18.0.0] - 2026-12-06

Axiom can leave files out when adding, extract straight from Explorer without a
dialog, extract just part of an archive, and tidy up after itself by testing new
archives and recycling the files it has finished with. The archive format and
the archives Axiom writes are unchanged.

### Added

- Leave files out when adding. `axiomc a`, `u`, `f` and `s` take `--exclude`
  (`-x`) and `--include` (`-i`) patterns, `--exclude-from` and `--include-from`
  pattern files, and `@FILE` lists of inputs; the Add dialog has **Leave out**
  and **Only include** fields on its General page. A name such as `*.tmp`
  matches at any depth, a path such as `src/build` from any folder, and
  `cache/` folders only. A synchronize removes newly excluded entries from the
  archive.
- **Extract here** and **Extract to its own folder** in Explorer's Axiom
  submenu, for one archive or many at once, in one progress window and without
  a dialog. The folder is named after the archive, and an archive that already
  holds a single folder of that name is not given a second one around it.
  Existing files are never replaced.
- The Extract dialog, opened while browsing inside an archive, can extract just
  the selected items or everything in the folder on screen, placed directly in
  the destination without the archive folders above them.
- **Delete the archive after extracting** in the Extract dialog moves the
  archive, with every volume of a multi-volume set, to the Recycle Bin once
  extraction succeeds.
- The Add dialog can **test the archive after creating it**, **delete the files
  after archiving** (to the Recycle Bin, only after a clean success, and never
  when patterns left files out), and **put each item in its own archive**.
- **Test** takes several archives at once, from a folder in Axiom or from
  Explorer's **Test with Axiom**, and reports which failed. Explorer's Test no
  longer opens the main window.

## [0.17.5.0] - 2026-11-24

Axiom starts at once on PCs whose hard disks spin down, and its title bar shows
the folder or archive on screen. The archive format and the archives Axiom
writes are unchanged.

### Changed

- The title bar shows the location on screen, such as `D:\Downloads` or
  `backup.7z :: /docs`, as 7-Zip's file manager does, instead of just "Axiom".

### Performance

- Opening Axiom on a PC with sleeping hard disks no longer leaves the file list
  empty for many seconds while each disk spins up in turn. This PC lists the
  drives from what Windows already knows and fills in labels and sizes as each
  drive answers, all at once; the folder tree and address list name drives from
  that and take drive icons from the drive type instead of reading each drive.
  A hidden folder tree is no longer restored or followed until it is shown, the
  icons of programs, shortcuts and icon files are read in the background, and
  known folders are not listed at start-up just to draw an expand arrow.

## [0.17.4.0] - 2026-11-23

Find files can stop a search and closes without freezing Axiom, content search
leaves cloud-only files alone, and Axiom opens on `"C:\"`. The archive format
and the archives Axiom writes are unchanged.

### Added

- Find files can stop a search: while one runs, **Search** reads **Stop**, which
  ends it at once and keeps what it has found.

### Fixed

- Closing Find files during a search froze Axiom until the search noticed:
  12 seconds for a content search of a drive here, over two minutes once, while
  a thread waited for Windows to open a file, which an antivirus scan can hold
  up for that long. The window now closes at once and the search ends on its
  own.
- A content search no longer opens OneDrive or other cloud-only placeholder
  files, which downloaded them, nor opens such files as archives; they count
  as skipped.
- Opening Axiom on `"C:\"` from a command line or Explorer reported that `C:"`
  does not exist: Windows reads the backslash before a closing quote as
  escaping it. A trailing quote is now read as that backslash.

## [0.17.3.0] - 2026-11-23

7z, RAR, ISO, CAB and TAR archives whose paths run past 260 characters extract,
and those archives extract in about half the time and disk space. The archive
format and the archives Axiom writes are unchanged.

### Fixed

- Extracting a 7z, RAR, ISO, CAB or TAR archive failed outright when a path in
  it came near Windows' 260-character limit, as a Python install inside one
  does: the ComfyUI portable 7z failed with "could not create extracted file",
  from the command line and when dragged out of the window, and nothing was
  extracted. Axiom staged these archives in the temp folder, whose prefix
  pushed such paths over the limit, and its programs did not declare
  themselves long-path aware, so Windows refused long paths even with long
  paths turned on. Every Axiom program now declares long-path awareness, and
  when Windows has long paths turned off the error says how long the path is
  and how to turn them on.

### Performance

- 7z, RAR, ISO, CAB and TAR archives are staged inside the destination and each
  file moved into place, instead of staged in the temp folder and copied: half
  the disk space and much less time. The 6.3 GB ComfyUI portable 7z extracts
  in 108 s.

## [0.17.2.0] - 2026-11-15

Fixes the start-up error 0.17.1.0 showed when Axiom opens at This PC. The archive
format and the archives Axiom writes are unchanged.

### Fixed

- Axiom started with "This PC" as its location, the default, reported that
  `C:\Program Files\Axiom\This PC` does not exist. 0.17.1.0 read the start
  location as a folder beside Axiom.exe; it now does so only for a relative
  path that exists there.

## [0.17.1.0] - 2026-11-15

Dragging files out of an archive to Explorer is several times faster and shows
its progress, the address bar opens drives picked from its list, and typed paths
and sizes are checked more carefully across the program. The archive format and
the archives Axiom writes are unchanged.

### Fixed

- Pressing Enter in the address bar after picking a drive from its list
  reported "The location does not exist": the field kept the drive's label,
  such as `DATA-A (D:)`, instead of its path. The field now shows the path,
  and the address bar reads labels, `D:`, quoted paths, `%VARIABLES%`, `file:`
  links, relative paths and archive paths without spaces around `::`.
- Double-clicking an ordinary file such as a `.txt` in the file list said it
  was not a supported archive instead of opening it with its program.
  Dropping a single folder or ordinary file on the window said the same
  instead of offering to add it to an archive, and choosing a file in the
  folder tree did the same instead of showing it in its folder.
- Path fields in dialogs accept quoted paths and `%VARIABLES%`, read `D:` as
  the drive's root, and refuse a relative path, which used to land in
  whichever folder Axiom was started from.
- Size fields refuse negative numbers; a volume size of `-1` was read as
  16 EiB. A recovery percentage such as `12.5` or `10%` is refused instead of
  read as 12 or 10.
- `axiomc` size and count options refuse signs, decimals and trailing text:
  `--block-size 1.5m` was read as 1 MiB, `12abc` as 12, and `--threads -1`
  failed with "vector too long".
- An empty card reader or DVD drive no longer brings up Windows' "There is no
  disk in the drive" box while Axiom lists drives or searches This PC, and the
  folder tree and address list no longer wait on a disconnected network drive
  for its label. This PC names network and CD drives as such.
- Dragging entries out of an archive to Explorer is several times faster and
  shows its progress throughout. Axiom extracts them when the mouse is released,
  with its progress window, and hands Explorer ordinary files, which Explorer
  copies with its own copy engine and progress dialog, as with 7-Zip and
  WinRAR. Explorer used to read every file back through a stream instead: the
  970 MB Ghidra distribution took over two minutes to arrive, with no progress
  on screen. Axiom stays usable while Explorer copies, removes the temporary
  copy as soon as Explorer has finished with it instead of at exit, and asks
  before closing during such a copy. Temporary files left at exit are removed
  with a progress window when that takes more than a moment.

## [0.17.0.0] - 2026-11-15

Find files is rebuilt: it searches several times faster, refines results
without reading the disk again, finds text inside files in folders and inside
archives, and sorts, exports and leaves out folders. The archive format and the
archives Axiom writes are unchanged.

### Changed

- Find files is several times faster and refines without searching again. It
  reads folders on eight threads and opens each archive once, shows results
  while it runs, and keeps what it found, so editing the query or the match
  options re-matches those results in memory. Searching `C:\Program Files`
  (316,830 items, including archives) took 0.7 s instead of 4.2 s, and changing
  the query then took about 0.2 s instead of another full search.
- Find files understands the instant filter's language: several terms, quoted
  phrases, `-` to exclude, `*` and `?` wildcards, and the `name:`, `ext:`,
  `path:`, `size:`, `date:` and `type:` fields. A plain phrase with spaces now
  needs quotes to match as one piece. A field it cannot read is reported instead
  of silently matching nothing. Hidden and system items are searched only when
  the file list shows them.

### Added

- Find files searches inside files. Fill in **Containing text** and it reads the
  files whose names match, in folders and inside archives, and lists those that
  contain the text, as UTF-8 or UTF-16. AXAR and ZIP contents are read in
  memory, each solid block decoded once; 7z, RAR, ISO, CAB and TAR entries are
  unpacked to a private temporary folder and deleted again. **Skip files over**
  (64 MB by default) bounds what is read. Looking for "license" in the `.txt`
  files under `C:\Program Files` (3,694 read) took 3.1 s, against 7.4 s for
  `grep -rli`, and found every file grep found, 10 that its walk missed, and
  12 inside archives.
- Find files sorts its results: click a column heading, and again to reverse.
  Names sort as Explorer sorts them (`file2` before `file10`), and results
  found while the search runs merge into the order shown.
- Find files shows the packed size and CRC-32 of items inside archives, in new
  Packed and CRC-32 columns.
- Find files has a menu on its results (Go to, Open, Open containing folder,
  Copy path, Copy name, Select all) and exports them as CSV, tab-separated
  values or a list of paths. Exported cells that a spreadsheet would read as a
  formula get a leading apostrophe.
- Find files can leave folders out: **Exclude folders** takes names or paths
  with wildcards, such as `node_modules; .git`, on disk and inside archives.
- Find files remembers the last 20 names and containing texts in drop-down
  lists, and keeps the sort order, column widths and excluded folders.

### Fixed

- Find files folds letters other than A to Z when matching names without Match
  case, so "Ärger" finds "ärger". It used the C locale, which folds ASCII only.
- Find results on Linux and macOS showed paths joined with a backslash.

## [0.16.0.0] - 2026-11-13

Archiving and extracting many small files is several times faster on Windows,
files extracted from a downloaded archive keep its Mark of the Web, the bundled
7-Zip engine is 26.06, and extracting without elevation restores access lists
again. The archive format is unchanged, and for the same input and settings the
same archive bytes are produced, except where an earlier build rounded a
seconds-only timestamp to the wrong second.

### Performance

- Archiving and extracting many small files is several times faster on
  Windows. Measured on 20,000 files of 1 to 8 KB (90 MB) on NVMe, against
  0.15.0.0: creating the archive takes 3.3 s instead of 12.1 s, and extracting
  it 14 s instead of 32 s, close to 7-Zip's 1.8 s and 12.9 s for the same
  files. The time went to the filesystem, not the codec: each source file was
  looked up seven to eleven times by name, each extracted file retried every
  parent folder and reopened itself three times after it was written, and
  hashing a small file allocated a fresh 1 MiB buffer. The scan now takes kinds
  and sizes from the directory listing, one handle answers every question about
  a source file, directory checks are made once per extraction, and an
  extracted file is renamed and given its metadata through the handle that
  wrote it. Archive contents and listings are unchanged.
- `axiomc l` reads an archive's directory once instead of three times, and
  selecting an archive in the file manager reads it once instead of twice.
- The file manager no longer freezes when you leave an archive that is still
  opening, or type a new search while the last one is still scanning an
  archive.
- Large folders sort and filter without copying every item on the UI thread,
  and marquee selection and type-ahead no longer scan or copy every row on each
  mouse move or keystroke.

### Security

- Files extracted from a downloaded archive now carry its Mark of the Web, as
  Windows Explorer's own ZIP extraction does, so SmartScreen, Office Protected
  View and attachment warnings still check them. When the archive's
  `Zone.Identifier` puts it in the Internet or Restricted zone, AXAR, ZIP, 7z,
  RAR, ISO, CAB and TAR extraction, the self-extractor, and files opened or
  dragged out of an archive in the file manager all write the same mark, reduced
  to `ZoneId`, `ReferrerUrl` and `HostUrl`, without moving restored timestamps.
  A file's own stored mark is never restored over the archive's. Choose every
  file (the default), only risky types, or none with `--mark-of-the-web
  all|risky|off` or **Settings > Security > Downloaded archives**.
- The bundled 7-Zip engine, which reads 7z, RAR, ISO and CAB archives, is
  7-Zip 26.06 (was 26.02). Releases 26.03 to 26.06 each fix bugs and
  vulnerabilities, including the archive parsers this engine runs on archives
  you open. The LZMA SDK sources behind the AXAR LZMA2 method move to 26.06 as
  well; their changes are refactors and compiler support, and encoded output
  is unchanged.

### Fixed

- Restored Unix timestamps on Windows are exact. They went through the gap
  between two clocks' current times, which moved ZIP and seconds-only times by
  up to 100 ns from run to run and could round a stored time to the wrong
  second.
- Extracting on Windows without elevation restores each file's access list
  again, and no longer warns "security descriptor could not be restored (error
  5)" for every file. The owner, group, and access list were set in one call,
  and setting an owner needs a right an unelevated user lacks even for their own
  files, so the whole call failed. When only the ownership is refused, the access
  list is now restored on its own and nothing is reported. Extracting from an
  archive made on another machine therefore applies its stored access list
  where it previously left the destination folder's permissions in place.

## [0.15.0.0] - 2026-11-11

Compression estimates are rebuilt. They are measured the way the archive is
written, show a figure the moment they start and refine it while you watch,
and state a range that matches their real error. The archive format is
unchanged, and for the same input and settings the same archive bytes are
produced.

### Changed

- Compression estimates are measured the way the archive is written. Probes
  are cut from the same type-sorted solid stream the AXAR writer builds, so a
  folder of small files is estimated as packed together rather than one file
  at a time; byte-identical files are counted once; probes run in parallel on
  the writer's own coding path; and the gain of the longer blocks used by
  levels 8 and 9 is measured instead of ignored. On the test sets, error fell
  from 4-33% (and around 200% on a duplicated tree) to under 1% at levels 1-7
  when fully sampled, typically 1-2% at level 9, and an estimate now takes a
  second or two instead of five to thirty.
- The stated range is a real 95% interval. It widens when few probes were
  possible, narrows to the model margin when every byte was measured, and
  confidence is rated from the width of that range.
- The Add to archive preview and the Information dialog now run the same
  estimator with the same limits and show the same three lines in the same
  units: size with share of original and saving, the range with confidence,
  then ratio, expected time, and how much was sampled.
- Estimates show a figure at once instead of a "Scanning selected files"
  message. While the file list is read, the preview shows a first guess from
  file types and sizes with a wide range; measured figures replace it level by
  level as probes land, and the range then narrows as sampling continues. A
  thin progress strip and a status line ("Refining • 4s of up to 30s") show how
  far through its time window the estimate is; it stops early once every level
  is confident.
- Estimate ranges on folders of large files are no longer several times too
  wide. Each file of 4 MB or more is now its own stratum instead of sharing one
  with every file of the same (or no) extension, and the GUI lets fast levels
  sample up to 128 MB within the time window instead of stopping at 32 MB. On
  the Silesia files, level 5 went from +/-24% (low confidence) to +/-5% (high
  confidence), against an actual error of 1.5%.

### Documentation

- Expanded the Windows GUI guide to cover the browser, every options and
  settings page, search, information and estimates, archive maintenance,
  snapshots, self-extractor windows, updates, setup, and confirmation/result
  dialogs. Corrected extraction scope, toolbar ordering, temporary-file
  cleanup, and cancellation instructions against the GUI implementation.
- Added current-release screenshots for all six Add pages, all eleven
  Settings pages, browser menus, search, information, extraction, progress,
  update review, snapshots, signing, recovery, volumes, and full self-extractors.

## [0.14.0.0] - 2026-10-05

Extraction is stricter about links and privileged metadata, and several
compression paths are faster. The archive format is unchanged: archives written
by any earlier build extract with this one, and for the same input and settings
the same archive bytes are produced (recovery records excepted; see Fixed).

### Security

- Extraction no longer writes through a link that sits at a file's temporary
  name. Files are now staged under a random name that is created new and never
  through a link, in both the AXAR and ZIP extractors. A link already present
  at a file's final name is treated as an existing entry by `--overwrite`
  (previously a dangling link was not) and is replaced rather than followed.
- Symbolic links stored in an archive are created after every file and
  directory instead of in directory order, so an archive cannot combine a link
  entry with later entries to redirect a write. If creating a link fails, that
  is now reported as a warning, and no metadata is applied to whatever is at
  that path.
- Restoring metadata no longer decides whether a path is a link from the mode
  stored in the archive. A link entry carrying a regular file's mode could
  previously have the permissions of its target changed; the path's type on disk
  now decides, and permission bits are never applied through a link.
- A directory entry applies its recorded mode and times only to a real
  directory, not to a file that happens to be at the same path, and not to a
  link that an entry for the same path has replaced it with (the time used to
  follow the link and change its target's).
- On Windows, restoring metadata no longer follows a link: timestamps are set on
  the link itself, and the stored security descriptor, which in archives Axiom
  writes describes the link's target, is not applied to a link.
- The update check refuses to follow a redirect from HTTPS to plain HTTP (the
  release data and the installer's digest travel that way) and ignores a
  release asset whose name is not a plain file name.
- On Windows, a Release build of the 7-Zip provider loads `7z.dll` only from
  beside the program (`backends\7zip`). Earlier builds, when that copy was
  missing, went on to look for `third_party\7zip\win-x64\7z.dll` relative to
  the folder the program was started in, so a library placed there would have
  been loaded. Source-tree builds (CMake and debug) keep that search, because
  they do not copy the library beside the program.

### Added

- [SECURITY.md](SECURITY.md) states what extraction promises for archives you
  didn't make and where it stops, including the Windows gaps that have no fix
  yet (the Mark of the Web, code-page arguments, the updater's trust model).
- `-DAXIOM_SANITIZE=address,undefined` builds the library and tools with those
  sanitizers, and CI now runs the whole test suite that way on Linux. The fuzz
  jobs cover only the decode surfaces; this one also covers extraction, the
  writers, encryption, recovery and the thread pool.
- `axiomc a`, `u`, `f`, `s` and `delete` work on `.zip` archives. They used to
  call only the AXAR writer, so `axiomc a project.zip src` produced an AXAR file
  with a `.zip` name and the others failed on a real ZIP. The format now follows
  the archive's contents, or its name when it does not exist yet; AXAR-only
  options are refused for ZIP.
- `--max-output SIZE` for `axiomc d`, `x`, `t` and `snapshot restore`, and
  `ExtractOptions::max_block_size`, bound the decoded size a stream, solid block
  or subframe may declare. `DecompressionOptions::max_output_size` now bounds
  blocks during `test_archive` as well. The default is unchanged (4 GiB). See
  "Archives you don't trust" in the CLI guide.

### Performance

All timings are from a 4-vCPU virtual machine, measured 2026-10-05; read them as
relative.

- The zstd, LZMA2 and Deflate backends compress and decompress their
  independently decodable chunks on several threads. They ran the chunks one
  after another, so `--threads 4` was no faster than `--threads 1`. Chunk
  boundaries and the codec settings are unchanged, so the encoded bytes are
  identical to the serial writer's. A 104 MB input on four threads: LZMA2 36.8 s
  to 10.7 s, zstd 2.34 s to 1.30 s, Deflate 3.4 s to 1.5 s. Memory in flight is
  bounded: LZMA2 encoders hold a dictionary each, so the number of chunks
  compressed at once is limited to what fits in about 3 GiB.
- Levels 8 and 9 no longer slow down sharply on long repeated runs. The optimal
  parser re-measured how far each of its eight recent offsets matches from
  scratch at every position, which is quadratic inside a run of one byte. It now
  carries the previous position's measurement forward when that measurement is
  still exact, so the result is the same match for the same position and the
  archive bytes do not change. 64 MiB of zeros at level 9 took 87.7 CPU-s and now
  takes 36.4; 5 MiB of one byte at level 9 went from 7.7 s to 3.5 s.
- An idle task executor no longer polls. Workers waited with a 100 microsecond
  timeout, so an executor that stayed alive between operations spent CPU doing
  nothing: 4 idle workers used 1.43 CPU-s per 3 s and 16 used 2.54. Workers, and
  threads waiting for a result, now sleep until work arrives or the result is
  ready (0.001 and 0.003 CPU-s over the same 3 s).

### Fixed

- Recovery records protect small and medium archives against scattered damage.
  Shards were 1 MiB, so a 10% record on a 62 MiB archive was 62 data shards and
  7 parity shards and eight single-byte errors in eight different shards defeated
  it. Writers now use as many shards as the 255 limit allows, never smaller than
  4 KiB: the same archive gets 231 and 24, and 100 MiB is 231 and 24 instead of
  96 and 10. The record stores its geometry, so older builds still read and
  repair the new records and the new build reads the old ones.
- Reed-Solomon encoding and repair are much faster. The inner multiply-accumulate
  uses AVX2 or SSSE3 byte shuffles (or 256-entry product tables) in place of a
  per-byte logarithm lookup; the parity bytes are identical. A 10% recovery
  record on a 100 MiB archive took 2.0 s (6.1 s of CPU) with 96 + 10 shards and
  takes 0.4 s (0.6 s of CPU) with 231 + 24; repairing scattered damage in the
  same archive took 7.8 s and takes 1.2 s.
- Archive writers build their output in a temporary beside the destination whose
  name used to be predictable (the destination plus `.tmp`), opened following
  links. Anyone able to write to that directory could plant a link there and have
  the archive written through it. Temporaries now carry 64 random bits in their
  name, so there is nothing to plant; the other sibling temporaries (single-file
  output, spools, SFX) were named from a clock or process id and a counter, which
  can be guessed too, and use the same random names. A temporary left behind by
  a killed process is no longer overwritten by the next run.
- Replacing an existing archive or output file now forces the new contents to
  disk before the rename that retires the old ones (and the directory afterwards),
  so a crash or power loss cannot leave a truncated file where the good one was.
  Creating a new file is unchanged.
- `axiomc keygen` made the secret key readable by everyone allowed by the umask
  and overwrote existing files. The secret key is now created readable by its
  owner only, nothing existing is overwritten or followed, and the key is wiped
  from memory afterwards (the old wipe could be optimized away).
- `random_bytes` no longer opens `/dev/urandom` through a stream on every call.
- `OperationControl::latest_progress` could, on CPUs that reorder loads (ARM),
  return a progress sample that mixes two updates. The reader now orders its
  loads before it re-checks the version.
- Password-protected archives no longer let their header choose how long a wrong
  password takes. The Argon2 lane count was checked with a 32-bit multiplication
  that wraps for lane counts of 2^29 and above, so a header with a huge lane
  count and almost no memory passed validation and kept one core busy for
  minutes. Key-derivation parameters are now checked in 64 bits and bounded as
  a whole: at most 16 lanes, and memory blocks times passes at most 2^21 per
  derivation and 2^22 across all password slots (Axiom writes 196,608), so the
  most a header can ask for is about six seconds per slot. `derive_key` refuses
  out-of-range parameters itself, and its work area is no longer zero-filled
  before Argon2 overwrites it.
- Extracting an archive no longer silently drops a hard link whose target comes
  later in the entry list. Replacing only the file a hard link points to (for
  example `axiomc a archive file` after editing it) leaves the link ahead of
  the new entry, and extraction used to skip the link without a message. It now
  writes the link's path from the target's bytes.
- Adding or updating files with explicit archive destinations no longer takes
  quadratic time in the number of entries. Adding 100,000 files to an archive
  of 100,000 entries took 463 s and now takes 9.6 s (4-vCPU virtual machine,
  measured 2026-10-05).
- Snapshot and deduplicated-archive directories now catch a file that has
  entries beneath it when another path sorts between them (`a`, `a.txt`,
  `a/b`); the earlier check compared only neighbours in sorted order.

### Changed

- Creating, adding, updating and syncing now refuse destinations that no
  extraction could restore: two items for one archive path (for example two
  inputs that share a file name) or an item beneath a file. Creation used to
  write such an archive, which could not be extracted faithfully.
- `axiomc t` checks the entry list as well as the data. It fails an archive that
  holds a path extraction refuses or a hard link with no file to share bytes
  with, and prints a warning for a path used by more than one entry or an entry
  beneath a non-directory. Existing archives still open, list and extract.
- `axiomc x`, `axiomc snapshot restore` and `axiomc t` now print the warnings an
  operation collects (metadata that could not be restored, links that could
  not be created, withheld privileged attributes) on standard error, up to 25
  of them. They were collected and never shown.
- An alternate-data-stream name that is empty or contains `\`, `/`, `:` or NUL,
  and a stored path that contains NUL, are rejected when the archive is read.
  Names such as `$DATA` and names with control characters are not restored on
  Windows, with a warning.
- Extraction withholds privileged metadata unless asked. Extended attributes
  outside the `user.` namespace on Linux (`security.*`, `trusted.*`,
  `system.*`, which include file capabilities) used to be restored whenever the
  kernel allowed it; they are now left out by default, and each file with
  withheld attributes gets one warning. The set-user-ID and set-group-ID bits of
  files used to survive or not depending on whether the ownership step that
  followed happened to succeed; they are now never restored by default. Pass
  `--restore-privileged` to `axiomc x` or `axiomc snapshot restore`, or set
  `ExtractOptions::restore_privileged_metadata`, to restore them from an archive
  you trust. Ownership is restored as before.
- A hard link is made only to a file the same extraction wrote. When that file
  was skipped (`--overwrite skip` over an existing file), excluded from the
  selection, or not yet written, the link receives the archive's own bytes
  instead of becoming another name for whatever was already there.
- Ownership is now applied before permissions, and only when it differs from
  what is on disk.

## [0.13.1.0] - 2026-09-13

This release changes how fast Axiom writes and reads archives, not what it
writes: for the same input and settings it produces the same archive bytes as
0.13.0.0.

### Changed

- Snapshot repositories and deduplicated archives now compress new chunks on
  several threads while the next chunks are read and hashed. Chunks keep their
  boundaries, compression settings, and order, so the archive bytes are
  identical to the previous serial writer. Creating a level-5 snapshot of the
  Silesia corpus fell from 16.7 s to 2.3 s on a 16-core Ryzen 9 5950X
  (automatic threads, measured 2026-09-13). Peak committed memory during that
  creation rose from 114 MiB to 644 MiB.
- Extraction and archive testing now decode upcoming blocks ahead of the
  reader and keep blocks that later files reuse, within a 256 MiB budget of
  decoded blocks. Extracting a snapshot of three copies of one file now reads
  16.3 MiB of the archive instead of 48.9 MiB, and extracting the Silesia
  snapshot fell from 0.90 s to 0.19 s on the same machine. Peak committed
  memory during that extraction rose from 13 MiB to 199 MiB.
- Testing an archive now validates every stored block and every snapshot chunk
  at any archive size, including data that only older snapshots still use.
  Previously an archive with more than 512 MiB of file data skipped blocks that
  no file referenced. Blocks in the large solid-block LZMA2 profile are also
  streamed in bounded pieces to check their whole-block checksum, so testing
  that profile takes about twice as long.
- Adding files no longer reads a same-size file twice when its content turns
  out not to be a duplicate, and the writer reuses solid-block buffers instead
  of regrowing them for every block. Archive bytes are unchanged. Creating an
  ordinary Silesia archive nevertheless measured 2% slower on the same machine;
  see [PERFORMANCE.md](PERFORMANCE.md) for the numbers.
- All documentation except `README.md` and `LICENSE` now lives in `docs/`, in
  the repository and in both release packages. Setup removes the copies that
  earlier versions installed beside `Axiom.exe`. The screenshots were retaken
  for the current interface, and the CLI guide now covers `axiomc --version`.

### Fixed

- Cancelling archive creation at level 8 or 9 could crash. A queued
  compression candidate could keep reading its input after the operation had
  released that input; Axiom now waits for the candidate before unwinding.

## [0.13.0.0] - 2026-09-05

### Added

- Rebuilt the in-app benchmark around a versioned, reproducible measurement
  protocol. It now calibrates fixed-duration batches outside the recorded
  passes, reports medians and robust spread, offers a 5-10 pass stable mode,
  discards any sample crossed by Pause, and verifies every decompression.
- Added benchmark summary cards, phase/pass progress, topology-aware thread
  choices, pre-run memory estimates, saved benchmark choices, raw CSV export,
  automatic local history, and automatic comparisons with the previous
  matching generated-corpus run.
- Added a type-to-filter popup for filesystem folders and open archives. It
  stays out of the normal layout, reports live match counts, and supports plain
  text, quoted phrases, `*` and `?` wildcards, exclusions, and `name:`, `type:`,
  `ext:`, `path:`, `size:`, and `date:` fields without rereading the location.
- Added normal file-manager clipboard and organization commands: Copy, Paste,
  Rename, and New folder. Filesystem changes use the Windows shell; editable
  AXAR and ZIP archives use the same transactional update engine as drag and
  drop. Copying archive entries materializes them safely for pasting elsewhere.
- Added multi-archive extraction. Selecting two or more archives extracts each
  into its own collision-safe subfolder under one chosen destination, with one
  cancellable phased progress operation.
- Added a safe, visual plan for Update, Freshen, and Synchronize. Before any
  archive write, Axiom shows every add, replacement, removal, unchanged item,
  ignored item, and mapping conflict with filterable counts and logical-size
  impact. Conflicts block the operation, synchronization removals are called
  out explicitly, and the plan is rescanned after approval so a changed source
  or archive must be reviewed again.
- Unified archive Information with storage analysis: metadata, capabilities,
  physical and logical totals, format overhead, compression and deduplication
  savings, and largest files now share one dark native window and one archive
  information workflow.
- Added a dedicated one-click Snapshot timeline with change inspection and
  selected-snapshot extraction. Existing Analyze toolbar and shortcut settings
  migrate to Snapshots without restoring buttons that users removed.
- Added first-class GUI creation and capture for snapshot repositories. The
  Archive menu can create an initial named AXAR snapshot with the full archive
  options dialog, then append timestamp-named captures through the normal
  password, progress, cancellation, and refresh paths.
- Smoothed every code-defined toolbar and dialog glyph using supersampled alpha
  rendering and rounded strokes, matching the antialiasing of the Fluent icons
  across standard and high-DPI displays.
- Fixed customizable toolbar commands that could appear as empty owner-drawn
  rectangles when their command was missing from a duplicated draw allowlist.
- Fixed main and child window placement growing again on each restart after a
  move between monitors with different DPI scaling.

## [0.12.0.0] - 2026-08-25

Unified ZIP backend and direct split-volume creation release.

### Changed

- Unified ordinary, split, and SFX ZIP container I/O on minizip-ng. miniz now
  supplies only raw Deflate/Inflate to product targets. ZIP entry data,
  ZipCrypto, and WinZip AES-256 are streamed in bounded chunks, while unchanged
  entries are raw-copied during atomic rewrites.
- Split ZIP creation now writes directly into a staged volume set and installs
  the complete set transactionally, instead of creating and repartitioning a
  complete ordinary ZIP.

### Fixed

- Reopening a previously written split disk to patch a raw entry header no
  longer truncates that volume. The vendored split stream now distinguishes a
  new disk from a revisit and accounts overwrites by physical file position.

## [0.11.0.0] - 2026-08-22

Archive format freeze, faster archive opening, and update verification release.

### Added

- Added `axiomc --version` (also `-V` and `version`), printing one
  machine-readable `axiomc <version>` line to standard output. Packaging and
  scripts previously had no way to read the installed version, and the flag
  fell through to "unknown command".
- Registered every case in the round-trip suite as its own CTest test, and gave
  the test binary `--list` and `--test <name>`. A failed check aborts the
  process by design — checks run inside library callbacks that sit behind
  `catch(...)` handlers, where a thrown failure would be swallowed — so a
  single-process run stopped at the first failure and hid every later case. The
  suite still runs end to end when invoked with no arguments.
- Carried the libFuzzer corpus between CI runs, on Linux and Windows, and
  minimized it afterwards. Each run previously started from zero coverage, so a
  60-second budget never reached beyond the shallow decode paths.

### Fixed

- Refused an update download whose release asset publishes no SHA-256 digest,
  instead of accepting it as verified. The installer is launched elevated, so
  an unverifiable download is now reported and skipped.
- Re-verified the downloaded installer against its published digest immediately
  before launching it. The file is staged in a user-writable directory and the
  confirmation prompt can stay open indefinitely, leaving a window between the
  original check and the elevation.
- Resolved `tar.exe` from the system directory in the system-provider test,
  matching what the library itself does. A bare `tar` picked up whichever build
  came first on `PATH`, and the MSYS/Git build reads a `C:\...` argument as a
  remote host and fails.

### Changed

- Cleared build leftovers from the source tree after a successful MSVC build.
  Incremental link and LTCG byproducts (`.ilk`, `.iobj`, `.ipdb`, `.exp`) are
  removed from the output directory, and compiler scratch that lands outside
  `IntDir` — `vc###.pdb`, stray `.obj`, `.idb`, `.tlog` — is removed from the
  tree, where nothing previously collected it. Executables, the SFX runtime
  modules, the bundled backend, the static libraries the projects link, and
  every `.pdb` are kept, so the installer and a release crash report are
  unaffected. `-SkipCleanup` leaves the tree untouched; `-DeepClean` also
  discards the intermediate object tree, which forces a full rebuild next time
  and so is not the default.
- Opened an archive with one directory read instead of five. Browsing asked the
  provider for its capabilities and for its entries separately, and the
  capability probe read the directory twice more on its own, so the same parse
  was paid for five times. Providers now answer both from a single pass, and
  moving between directories inside an open archive reuses the catalog's
  capabilities instead of re-probing the file on every navigation. A 65 GiB
  deduplicated archive holding 80,680 entries opened in 1.28 s rather than
  2.09 s, using half the CPU; the directory read itself is 226 ms of that.
- Froze the archive format. The magic prefix, the 16-byte header layout, the
  container versions, and the eight assigned required-flag bits are fixed, and
  are now asserted at compile time. A new required flag may only take an
  unassigned bit from `0x0100` upward, and only for a profile that stays off
  unless a user asks for it, so an archive written with default options by any
  later 1.x release opens on 1.0. Changing what a written archive already
  contains needs AXAR v6 and a major release. Golden fixtures now cover every
  frozen profile — the v4 baseline, and v5 with a capture report, extended
  metadata, encryption-v2 password slots, live deduplication, and a snapshot
  chunk table — and are checked byte for byte before being opened.
- Applied the project's warning level to the GUI, CLI, and test targets in the
  CMake build, which had been left at the default while only the library was
  raised. The MSBuild projects were already at `/W4`. Added an
  `AXIOM_WARNINGS_AS_ERRORS` option, off by default and enabled in CI, so a
  compiler upgrade on a floating runner cannot block a local build or a
  release package.
- Cleared the warnings GCC and Clang report once that level applies, so the
  option can be enforced on every platform. Container detection helpers that
  `container_formats.cpp` kept after the system providers moved into their own
  file were removed; the system providers are now confined to the Windows build
  they were always limited to; and the vendored miniz header's unused static
  helpers are suppressed at each include, since the file itself is covered by
  the dependency lock.

## [0.10.2.0] - 2026-08-21

Progress stability and file-selection reliability release.

### Fixed

- Made **Add to archive** accept folders as well as files from every entry
  point. When no live filesystem selection is available, it now offers native
  **Folder...** and **Files...** choices; folders are added recursively and the
  file picker retains multi-selection. Vanished selections and a deleted open
  archive are rejected before an operation starts.
- Stopped the per-file progress presentation changing at stage boundaries.
  Operation stages do not all report per-file byte totals, so the old caption
  disappeared from transient snapshots even though the corresponding bar
  intentionally remained visible.
- Made synchronization plan and compression-result rows independently sticky.
  A plan can arrive before compression statistics; the old count-based layout
  populated the plan's hidden second row and revealed it only after another row
  appeared.
- Made benchmark report text use the palette's guaranteed foreground color and
  refresh its brushes when the application, Windows, or high-contrast theme
  changes.

### Changed

- Removed the redundant numeric captions beneath the overall and per-file
  progress bars, along with the **Details** button and its elapsed,
  checkpoint-age, and archive-read diagnostic labels.
- Added native horizontal scrolling to the benchmark report alongside its
  vertical scrollbar, including mouse-wheel, keyboard, page, and thumb-track
  navigation.

## [0.10.1.0] - 2026-08-21

Native UI clarity and window-persistence release.

### Fixed

- Main-window and dialog dimensions now survive display changes. Centered child
  windows retain their saved size and maximized state, with dialog dimensions
  DPI-scaled and kept inside the active monitor.

### Changed

- Expanded native, task-oriented tooltips across non-obvious archive, settings,
  progress, color, column, and update controls. Editable combo boxes now retain
  their tooltip over the embedded text field, including when controls are
  disabled, resized for DPI, or restyled for a theme change.

## [0.10.0.0] - 2026-08-21

AXAR deduplication GUI and tooltip consistency release.

### Added

- Exposed live AXAR deduplication in the Windows Add to archive dialog, including
  validated minimum, average, and maximum content-defined chunk sizes. The
  normal Information dialog now reports live-deduplication and snapshot state.

### Changed

- Unified Windows tooltips behind the XactCopy Native tooltip-manager pattern.
  Tooltips now follow dialog DPI and theme changes, cover labels reliably, and
  remain available on disabled controls so unavailable options can explain why.

## [0.9.2.3] - 2026-08-21

Live content deduplication and progress reporting release.

### Added

- Added an opt-in AXAR v5 live-deduplication profile (`axiomc a --dedup`) with
  persisted content-defined chunk geometry, keyed identities for encrypted
  archives, mutable add/update/sync/delete/move workflows, and repack garbage
  collection. Snapshot repositories now share the same versioned chunk engine.
- Coalesced exact whole-file duplicates during an ordinary archive's initial
  create pass instead of waiting for a later add or repack.

### Changed

- Simplified the operation progress window. It now shows six lines and two
  bars instead of eighteen labelled readouts, and keeps elapsed time, time
  since the last update, and archive bytes read behind a **Details** button.
  The add/update/remove/unchanged plan counters get their own row rather than
  borrowing the compressed-size and ratio fields.

### Fixed

- Showed live progress while dragged archive entries are copied from Axiom's
  staging directory to the drop target. The copy is driven by shell callbacks
  on Axiom's own UI thread, so the progress window it owned could neither
  repaint nor accept a Cancel click, and a large drag looked like it had hung.
  That window now runs on its own UI thread, so progress advances throughout
  and Cancel works during the copy.
- Stopped reporting a percentage and byte counts that measured different things
  during a multi-phase operation. The bar and percentage span the whole
  operation; the counters and the time remaining are labelled as belonging to
  the current stage.
- Gave the command line the same throughput measurement the window uses. It was
  dividing completed bytes by total elapsed time, which lagged any speed change
  for the rest of the run and reported 0 B/s while the first solid block was
  still being assembled.
- Replaced a sub-second time remaining that displayed as "0s left" with
  "finishing", and stopped animating an indeterminate per-file bar when the
  backend reports no per-item size.
- Stopped the per-file progress bar blinking out during an operation. Whether a
  progress report carries a per-item size is not stable across snapshots, so
  the bar is now shown or hidden once per operation instead of being decided
  frame by frame.
- Matched the two progress bars in height, and removed the band of empty dialog
  above the buttons during operations that report no compression figures or
  plan counts.
- Fixed a duplicated status line left behind when the progress window grew to
  make room for the compression figures. The rows below the new one moved
  without the vacated band being repainted, so the status text appeared twice.

### Validation

- Release MSVC solution build and the complete codec/archive/safety/fuzz suite
  passed with no warnings or errors.
- CLI create, integrity-test, repack, and post-repack integrity checks passed
  for the new live-deduplication profile.

## [0.9.2.2] - 2026-08-06

Large-window and large-solid-block release.

### Added

- Added native Axiom and LZMA2 dictionary/window controls through the 4 GiB
  user-facing limit, with the 32-bit wire ceiling validated consistently by
  the library, CLI, GUI, and external-codec reader.
- Added the AXAR large-solid profile for LZMA2 blocks from above 4 GiB through
  64 GiB, using temporary-file staging and bounded AXEC subframes with a
  required compatibility flag.
- Added boundary, malformed-geometry, stable-final-chunk, and CLI smoke
  regression coverage for the new limits.

### Fixed

- Kept one LZMA2 property across every external-codec frame, including a short
  final frame, preventing release-runtime aborts during large-dictionary
  streams.
- Rejected oversized size arguments and out-of-range match distances before
  narrowing or allocation.
- Included both full and Mini SFX runtime modules in installer and portable
  packages so every documented `--stub` tier works after installation.

### Validation

- Release MSVC solution build and complete codec/archive/safety/fuzz suite
  passed, including the 4 GiB boundary coverage.
- Release CLI 4 GiB LZMA2 creation smoke test passed and left no temporary
  artifact.

## [0.9.2.0] - 2026-08-05

Reliability and interface refinement release.

### Added

- Added high-confidence early stopping to compression preview curves when all
  tested levels have converged.
- Added a compact settings-style navigation layout and an icons-only toolbar
  display mode with hover highlighting.

### Fixed

- Hardened AXAR snapshot-manifest and chunk-table count validation so malformed
  archives cannot trigger multi-gigabyte vector allocations.
- Added regression coverage for the malformed allocation cases found by CI
  fuzzing.

### Validation

- Release MSVC build and complete codec/archive/safety regression suite passed.
- Rebuilt Windows AddressSanitizer/libFuzzer targets, ran both fuzzers for 30
  seconds, and replayed the exact CI crash artifact without findings.

## [0.9.1.0] - 2026-08-03

Performance maintenance release.

### Changed

- Optimized LZ77 candidate analysis, parser ring indexing, tree candidate
  scheduling, and the level-9 greedy search while preserving the AXC format.
- Added opt-in codec phase profiling for identifying ratio-neutral hot paths.

### Validation

- The full levels 1-9 regression matrix passed all 108 compression and
  decompression round trips. Archive bytes were unchanged at 17 of 18 corpus
  and level pairs; the remaining level-9 Silesia result differed by 71 bytes.

## [0.9.0.0] — 2026-08-02

Configurable, signable self-extracting archives and AXAR v5 capabilities.

### Added

- A native SFX v2 wrapper anchored to the end of the PE image, with a bounded
  descriptor, payload integrity hash, configuration TLV, and Authenticode-safe
  payload location. Existing v1 SFX files remain readable.
- Full and Mini SFX runtimes with GUI/console operation, silent and scripted
  modes, destination templates, license acceptance, selective extraction,
  run-after-extract controls, elevation policy, free-space checks, logging, and
  stable exit codes.
- AXAR v5 fidelity, password-slot encryption, append-generation, seekable
  extraction, and snapshot repository profiles, with malformed-input and fuzz
  coverage for the new parsing surfaces.
- Reproducible vendored-dependency lock verification across Windows, Linux, and
  macOS, including the refreshed 7-Zip, miniz, minizip-ng, and Monocypher
  components.

### Changed

- SFX creation, extraction, GUI controls, and CLI configuration now share the
  same validated options and read-only decode facade.
- AXAR v4 remains readable, while optional and additive v5 features reject
  unknown required capabilities instead of attempting an unsafe interpretation.

### Fixed

- Cross-platform dependency-lock checks now hash canonical text consistently,
  and all SFX sources are included in the Linux and Windows fuzz builds.
- Portable CLI builds now include the shared SFX configuration parser.
- The Authenticode regression test no longer depends on hosted Windows
  certificate-store services.

## [0.8.0.0] — 2026-07-30

Faster archive update, freshen, and synchronize.

### Changed

- Synchronization is now one planned transaction: unchanged compressed blocks
  are copied directly, changed and new files are compressed once, removed files
  are omitted in the same rewrite, and recovery data is rebuilt once after the
  final contents are known.
- Archive comments, locking, and signing fold into synchronization
  finalization instead of triggering extra rewrites.
- Recovery-parity generation is parallelized with bounded memory use.

### Added

- Path-aware update and synchronization for AXAR and ZIP, so GUI operations
  preserve the intended archive-relative paths.
- A fast no-op path when the source and archive already match.
- Explicit compare, copy, recovery, and commit progress phases, plus added,
  updated, removed, and unchanged counts.
- Round-trip coverage for the single-pass synchronization transaction.

The AXAR on-disk format is unchanged; existing archives remain compatible.

## [0.7.1.0] — 2026-07-29

### Changed

- Retuned the built-in file-type compression profiles around measured
  speed/ratio Pareto points. Text, structured data, and binary profiles use the
  level-7 tree matcher; mixed folders use level 5; already-compressed media
  keeps the level-1 fast-rejection path. Levels 8–9 remain explicit choices.
- Expanded the live compression-estimation graph in Add to archive and reduced
  excess width in the profile and compression-option controls.

### Fixed

- Modal dialog shutdown transfers activation directly back to the main window,
  removing close-time flicker and preventing the main window from dropping
  behind an underlying Explorer window. Applied to Settings, About, Find,
  Benchmark, information/estimate, archive-feature, password, message, and SFX
  dialogs.

## [0.7.0.0] — 2026-07-29

Selectable block compression methods.

### Added

- AXAR block methods: Axiom adaptive, Zstandard 1.5.7, LZMA2 (LZMA SDK 26.02),
  Deflate, and Store.
- The bounded AXC v10 external-codec envelope, with independent chunks, strict
  geometry validation, exact input consumption, stored fallbacks, and
  cooperative pause/cancel checkpoints.
- Format-aware compression profiles and method-specific controls for native
  levels, LZMA2 dictionary and fast-bytes settings, and HC4/BT4 selection.
- A live Add-to-archive compression prognosis: one shared sample produces every
  level point, with predicted size, savings, uncertainty, and click-to-select.

### Changed

- Hardened GUI validation for paths, numeric fields, output/input collisions,
  signing keys, split-volume limits, and benchmark inputs.
- Polished dark/light rendering, tooltips, DPI behavior, and dialog sizing.

### Compatibility

Axiom adaptive continues to emit AXC v9. Zstandard, LZMA2, and Deflate emit
AXC v10 and require 0.7.0.0 or newer to decode. Encryption, signatures,
recovery records, volumes, metadata, and SFX packaging are codec-independent.

## [0.6.0.0] — 2026-07-28

### Added

- A dedicated native SFX module embedded into Axiom, producing self-extracting
  archives without shipping or materializing a separate stub executable.
- Unified **Information** for files, folders, archives, and multiple
  selections, including background compression estimates.
- Full file-list column customization: visibility, ordering, persisted widths,
  and direct header reordering.
- **Tools > Delete Axiom temporary files**, with active-item protection,
  optional secure wiping, background execution, and reclaimed-space reporting.

### Changed

- Reorganized the native menu structure, and improved menu switching,
  customizable shortcuts, toolbar configuration, selection behavior, and
  repainting.
- Automatic update checks are silent on startup, with reliable retry after a
  failed check.
- Improved settings layout, dialog theming, parent-window activation, and
  file-browser responsiveness.

## [0.5.1.0] — 2026-07-26

### Changed

- Integrated the shared `Wimukthi.Win32Theme` framework for native light/dark
  mode, High Contrast, title bars, and standard-control theming, while
  preserving Axiom's custom accent palette, owner-drawn controls, menus, and
  icon styling.
- Pinned the shared theme dependency for reproducible CI and release builds.

### Added

- Complete third-party notices, and packaged Wimukthi.Win32Theme and
  Darkmodelib licensing plus corresponding Darkmodelib source.

### Fixed

- Windows fuzz build, by compiling the direct `7z.dll` adapter and linking its
  COM dependencies.
- Operation-progress window theme refresh when Windows or Axiom appearance
  settings change.

## [0.5.0.0] — 2026-07-26

### Changed

- Replaced the 7-Zip console-process backend with direct, in-process `7z.dll`
  integration. Portable and installer packages ship `7z.dll` without `7z.exe`,
  and no separate 7-Zip installation is required.

### Added

- Structured listing, testing, extraction, encrypted-archive passwords,
  progress, pause/cancel, and split-volume handling for the read-only
  7z/RAR/ISO/CAB providers.
- An app-wide custom accent color picker, and polished keyboard focus
  rendering.

### Fixed

- Hybrid ISO/UDF browsing now shows complete disc contents.

## [0.4.1.0] — 2026-07-24

GUI rendering and theme handling only; the archive format and codec are
unchanged.

### Fixed

- Checkbox and radio-button rendering, with stable antialiased indicators in
  both themes.
- Background-color mismatch between owner-drawn and native control labels.
- Live Dark↔Light Settings transitions, including duplicate combo arrows, ghost
  borders, and hidden-page drawing artifacts.

### Changed

- Brought the light theme to visual parity across the main window, dialogs,
  settings navigation, tabs, buttons, scrollbars, toolbars, and icons, while
  preserving native high-contrast colors and behavior.

## [0.4.0.2] — 2026-07-22

### Added

- AXC v9 decoder support and an opt-in parser-checkpoint swarm candidate.
  Independent DP tiles retain the full block window and are written only when
  their complete payload is smaller.
- Swarm parsing extended to levels 1, 8, and 9, with deterministic
  encoder-selected candidates and legacy representations kept as bake-off
  fallbacks.
- A fully in-memory, deterministic GUI benchmark with automatic sizing,
  repeated phases, continuous mode, and rolling throughput, variation,
  stability, and verification telemetry.
- File-type-oriented compression profiles and selectable estimation levels.
- macOS in the build-and-test matrix.

### Changed

- Reduced the level-9 DP working set with compact recent-distance state, 8-byte
  parse decisions, and a live cost-frontier ring. The recorded enwik9 run cut
  peak commit by 39.8% and wall time by 9.9% with identical archive bytes.
- Logical processors are discovered across Windows processor groups while
  automatic block geometry stays based on physical cores.

### Fixed

- POSIX filesystem, timestamp, process, large-file, and ARM64 BLAKE3
  portability issues.

## [0.4.0.0] — 2026-07-16

AXC format version 8, and the complete published benchmark suites.

### Added

- Entropy-coded distance footer bits, with a raw-stream bake-off fallback.
- Per-lane literal model selection, including clustered order-1, match-byte,
  and full-previous-byte contexts.
- Adaptive block geometry and tar-aware file transforms, selected only when
  they make the archive smaller.
- Executable, delta, and 16-bit numeric transforms with deterministic bounded
  decoding.
- Silesia and enwik8 cross-codec ratio and throughput graphs, with raw CSV
  results committed under `bench/results/`.

### Security

- Transform metadata range counts are validated before allocation, preventing
  malformed archives from requesting excessive memory.
- Windows and Linux fuzz builds cover the transform and split-ZIP sources plus
  minizip-ng.

## [0.3.0.0] — 2026-07-15

### Added

- AXC v7 hybrid blocks, stronger literal contexts, recent-distance coding, and
  validated numeric and tar-member transforms.
- An operation-scoped work-stealing executor, so independent block, layout, and
  entropy work can share all available physical cores without a fixed thread
  ceiling.
- WinRAR RAR5 in the round-trip-verified cross-codec benchmark harness.

### Changed

- The GUI benchmark runs compression, decompression, and verification entirely
  in memory after custom input is preloaded.
- Reworked operation dialogs into persistent telemetry fields.

### Fixed

- False `0 B/s` reporting while many small files are read into the first solid
  block.

## [0.2.2.x] — 2026-07-04 … 2026-07-14

The 0.2.2 series was a rapid iteration on the GUI, the provider layer, and
packaging.

### Added

- Read-only view/extract/test for 7z, RAR/RAR5, TAR-family, ISO, and CAB
  through the system archive provider, with per-format associations and
  embedded archive icons (0.2.2.0).
- A bundled 7-Zip backend, so read-only formats work without user-installed
  tools, plus fast native ISO9660/Joliet browsing (0.2.2.3).
- A customizable keyboard shortcut system with a Settings > Shortcuts page, and
  restored Back/Forward browser history including selection, scroll, and tree
  state (0.2.2.12).
- Recovery parity progress reporting (0.2.2.34).
- An Explorer Axiom submenu with per-command icons, and richer `axiomc` startup
  diagnostics — version, build date, author, and CPU features (0.2.2.35).
- Adaptive compression estimation in the Information dialog, and direct
  read-only opening, testing, and extraction of complete AXAR and ZIP
  split-volume sets without reconstructing a temporary archive (0.2.2.38).

### Changed

- Split the archive container and the Win32 main window into focused
  translation units (0.2.2.3).

### Fixed

- GUI crash when browsing filenames not representable in the active ANSI code
  page (0.2.2.0).
- ZIP self-extracting archive selection, so enabling SFX preserves the ZIP
  format (0.2.2.38).
- Archive creation hardened around Unicode paths, unreadable or disappearing
  inputs, atomic output replacement, and split-archive validation (0.2.2.38).

## [0.2.1.0] — 2026-07-04

### Added

- The advanced I/O buffer setting, wired across compression, extraction,
  testing, update/rewrite, SFX creation, and embedded SFX extraction.
- Live Apply behavior for settings, so appearance and advanced options take
  effect immediately.

## [0.2.0.0] — 2026-07-02

### Added

- The archive provider layer groundwork, and miniz-backed ZIP support.
- The custom directory tree pane.

### Changed

- Improved archive information and capability UI, archive comment display, and
  provider-aware archive dialogs.

## [0.1.2.0] — 2026-07-01

### Added

- The detailed benchmark window foundation, with live compression and
  decompression metrics instead of a plain text log.
- Browse buttons for GUI fields that take file or folder paths.

## [0.1.1.0] — 2026-07-01

### Changed

- Improved default CPU scaling for compression and decompression without
  changing the archive format. `--threads 0` still means all detected hardware
  threads, and default block sizing now creates enough independent codec work
  to feed them.
- Removed major serial bottlenecks with bulk file reads and by reusing
  worker-computed block CRCs for parallel payloads.

## [0.1.0.2] — 2026-06-28

### Added

- The native Win32 benchmark dialog, wired into Tools > Benchmark.
- The CLI ASCII splash and interactive prompt when `axiomc` runs with no
  arguments.

### Changed

- Improved compression throughput without changing the archive format,
  including incompressible-data fast paths and lower single-worker overhead.

## [0.1.0.1] — 2026-06-27

First published release: the Inno Setup installer and portable zip, carrying
`Axiom.exe`, `axiomc.exe`, documentation, App Paths registration,
update/repair/remove maintenance handling, and dynamic light/dark setup
styling.

[Unreleased]: https://github.com/Wimukthi/AxiomCompress/compare/0.18.0.0...HEAD
[0.18.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.18.0.0
[0.17.5.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.17.5.0
[0.17.4.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.17.4.0
[0.17.3.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.17.3.0
[0.17.2.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.17.2.0
[0.17.1.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.17.1.0
[0.17.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.17.0.0
[0.16.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.16.0.0
[0.15.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.15.0.0
[0.14.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.14.0.0
[0.13.1.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.13.1.0
[0.13.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.13.0.0
[0.12.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.12.0.0
[0.11.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.11.0.0
[0.10.2.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.10.2.0
[0.10.1.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.10.1.0
[0.10.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.10.0.0
[0.9.2.3]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.9.2.3
[0.9.2.2]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.9.2.2
[0.9.1.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.9.1.0
[0.9.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.9.0.0
[0.8.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.8.0.0
[0.7.1.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.7.1.0
[0.7.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.7.0.0
[0.6.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.6.0.0
[0.5.1.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.5.1.0
[0.5.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.5.0.0
[0.4.1.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.4.1.0
[0.4.0.2]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.4.0.2
[0.4.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.4.0.0
[0.3.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.3.0.0
[0.2.2.x]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.2.2.38
[0.2.1.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.2.1.0
[0.2.0.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.2.0.0
[0.1.2.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.1.2.0
[0.1.1.0]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.1.1.0
[0.1.0.2]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.1.0.2
[0.1.0.1]: https://github.com/Wimukthi/AxiomCompress/releases/tag/0.1.0.1
