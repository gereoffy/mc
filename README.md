# GNU Midnight Commander — gereoffy's fork

This is a fork of [GNU Midnight Commander](https://github.com/MidnightCommander/mc).
It follows the upstream `master` branch closely and adds the features and fixes
listed below. Most fixes are also offered upstream as pull requests; the fork
carries them until they are merged there.

For the description of Midnight Commander itself see [README](README) and the
[upstream site](https://midnight-commander.org/).

For every push to `master` the following are published:

* a source archive, which builds with `./configure && make` (no autotools needed):
  [mc-latest.tar.gz](https://github.com/gereoffy/mc/releases/latest/download/mc-latest.tar.gz);
* packages for Ubuntu 22.04 and 26.04 (amd64), with sftp and the archive file
  system (libarchive 3.8.12 with 7-Zip AES built in), which replace the `mc` and
  `mc-data` packages of Ubuntu:
  [mc-latest-ubuntu22.04-amd64.deb](https://github.com/gereoffy/mc/releases/latest/download/mc-latest-ubuntu22.04-amd64.deb),
  [mc-latest-ubuntu26.04-amd64.deb](https://github.com/gereoffy/mc/releases/latest/download/mc-latest-ubuntu26.04-amd64.deb).
  Install the one of your release with e.g. `sudo apt install ./mc-latest-ubuntu26.04-amd64.deb`;
  apt installs the libraries it needs. They are built by `.github/scripts/build-deb.sh`,
  which can be run on other Debian based systems as well (tested on Ubuntu 22.04
  and 26.04 only).

## Only in this fork

### Archives

* **Archive file system based on libarchive** (`uarchive://`, `--enable-vfs-archive`):
  zip, 7z, rar, cab, lha, iso9660 and the compressed tar archives are opened with
  it (any other format libarchive reads can be entered as `file/uarchive://`),
  read directly, without unpacking them to a temporary directory.
  * Encrypted archives: the password is asked for (and asked again if it is wrong).
  * Entries libarchive cannot read are left out instead of failing the whole archive.
  * The start of the last read file is kept in memory, so viewing a file in a
    compressed archive again doesn't decompress the archive again.
  * Compressed tar archives (`.tar.gz`, `.tar.xz`, `.tar.bz2`, …) are opened with
    it too, so a big backup can be browsed without filling `/tmp`.
* **Copying out of an archive in the order the files are stored**: a solid or
  compressed archive is read in one pass instead of from its start again for
  every file (200 marked files of a `.tar.xz`: 45 s → 0.8 s).
* **Ctrl-PgDn on a file opens it as an archive**, whatever its name is: an
  archive without the usual extension, or a `.docx`, `.odt`, `.jar`, `.apk`
  file, which are zip archives.
* **Read-only btrfs image file system** (`ubtrfs://`, `--enable-vfs-btrfs`).

### Shell link (`sh://`)

* **Copying many files with one command**: the files are sent one after the
  other by a single remote `perl`, instead of one command and one round trip per
  file (10,000 small files: 7–8 minutes → 8 seconds). Needs perl on the host.
* **Uploading without a local temporary copy**: a written file is sent in 4 MiB
  pieces while it is written; Skip and Abort stop the upload.
* Error handling of the remote send, append and unlink scripts, and fixes of the
  `dd` based scripts (upstream PRs #5157, #5159 and fixes on top of them).
* Times in UTC: the file times are right even if the time zone of the remote
  host differs (a server running in UTC, for example), and keep the seconds
  (upstream ticket #5059; needs perl on the host).
* **Lost connections**: when the connection broke while it was not used (the
  server or a router dropped it after hours, the computer was asleep), mc
  connects again instead of failing with "Connection reset by peer".
* **Viewing large files (F3)**: the viewer reads the file in pieces as it is
  shown, End jumps to the end at once, instead of downloading the whole file
  first (a file of 17 GB...). The pieces read are kept in memory (up to 4 MB),
  so paging back and forth doesn't ask the host again, and the start read by
  the file type check is not read twice. Needs perl on the host, like the other
  speedups.
* **Ctrl-C while connecting**: stops connecting, e.g. to a host that doesn't
  answer, at once and without an error message (it was ignored until ssh gave up).

### SFTP

* **Faster directories**: listings are cached as on the other network file
  systems, so a directory with many files opens much faster, and going back to
  a directory doesn't list it again; Ctrl-R reloads it (upstream PR #5180).
* **SSH keys as with ssh**: your usual keys (`~/.ssh/id_ed25519`, `id_ecdsa`,
  `id_rsa`) are used without setting them in `~/.ssh/config`; the passphrase of
  a key is asked only if it's needed.
* **Host keys as with ssh**: a new host is shown with the same key type and
  fingerprint (`SHA256:…`) as `ssh` shows, so you can compare them; hosts that
  ssh already knows (also with hashed names, as on Ubuntu) are accepted without
  asking again, and newer servers with RSA host keys are not reported as unknown.
* **Password login**: a wrong password is asked again (up to three times, as by
  ssh); Esc or Cancel just goes back, without error messages; if the login fails,
  the error says so. Servers asking other questions (one-time codes, two-factor
  login) show their own questions (upstream PR #5162).
* **Uploads to small devices**: copying files to servers running dropbear
  (routers, embedded systems) no longer fails.

### FTP

* **Idle connections**: when the server has closed a connection that was idle
  for a while, mc connects again and repeats the command, instead of failing
  (Ctrl-R jumped to the parent directory, overwriting a file failed).
* **No password asked again**: mc also closes a connection not used for a minute
  (Options → Virtual FS → "Timeout for freeing VFSs"), and the next use
  connects again. The password you typed is kept in memory until mc exits (it
  is never saved to a file), so it isn't asked again for every new connection;
  a wrong password is forgotten.

### Viewer (mcview)

* **Filter (F6)**: show only the lines containing a string; long lines are
  wrapped (F2) as without the filter; Shift-F6 turns it off. A search (F7)
  looks at the lines shown only.
* **Search for the lines without a string** (F7, "Lines without it"): finds
  the next (or previous) line without a match; with the filter on, among the
  lines shown, e.g. filter for `vt_detect:`, then search for the lines without
  `queries=0`.
* **Wrapped lines are marked**: the continuation rows of a long line start with
  a dim `↪`, so a new line can be told from the rest of the previous one
  (`mcview_wrap_marker` in the ini file; empty turns it off).
* **Follow mode (like `tail -f`)**: at the end of a growing file the view
  follows the new data.
* Fast search for plain strings, also backwards and in data from a pipe, with
  progress when the size is unknown (upstream PRs #5205, #5206, #5215).
* Backward search for a regular expression (and the other non-plain searches)
  goes line by line: it took a time growing with the square of the distance
  to the match (hours in a large log), without progress or a way to stop it.
* "Ignore accents" option for normal searches (upstream PR #5216), also in
  Find File, for the file name (shell patterns, in place of "All charsets") and
  for the content.
* The status line shows the first and the last offset on the screen; F7 at the
  start of a file searches forward.

### Diff viewer

* Lines with UTF-8 text are drawn in screen columns: no leftovers of the panels at
  the right edge, tab stops and horizontal scrolling line up after accented and
  wide (CJK) characters (upstream PR #5220).

### File manager

* Copying or moving one file or directory offers the name of it in the other
  panel as the destination, ready to edit; a destination with the same name as
  the source is merged with an existing directory of that name, not copied into
  it (add a trailing `/` for that). Alt-Enter in the destination field inserts
  the name of the source file (upstream PR #5195).
* `cd` on the command line expands shell wildcards: `cd fo*`, `cd s*/i*2`
  (upstream PR #5210).
* The size of the current file is shown above the mini status line; the mini
  status has its own time format (`timeformat_ministatus`).
* The hint bar shows no random hints.
* ESC + Shift + digit means F11..F20 (for terminals without Shift-F keys).
* "Ignore all" on read errors doesn't freeze the copy (upstream PR #5170).
* F3/Enter on a remote file (sftp://, sh://, ftp://): the file type check
  (`file`, for `mc.ext.ini`) reads only the first 1 MiB, not a local copy of
  the whole file.

### Editor

* Fixes of upstream PRs #5070 (mcedit hanging on a macro) and #5071 (block file
  change detection).
