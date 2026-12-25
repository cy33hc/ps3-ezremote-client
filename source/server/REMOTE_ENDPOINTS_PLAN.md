# PS3 ezRemote Client — `/__remote__/` Endpoints Plan

Durable plan for the remote-site (web browser) half of the web API. The
web UI's remote pane calls **16 `/__remote__/*` endpoints**; the PS3 server
currently implements none of them (both the GET and POST paths fall through
to the static web assets / 404). `/version` and `/stop` are the only other
non-`/__local__` endpoints and are already implemented.

- **Repo:** `/home/cyee/ps4projects/ps3-ezremote-client`
- **Server code:** `source/server/http_server.cpp` / `http_server.h`
- **PS4 reference:** `/home/cyee/ps4projects/ps4-ezremote-client/source/server/http_server.cpp`
- **Web UI API contract:** `web/src/api/client.ts` (remote section, lines 229–513)
  and `web/src/App.tsx` (call sites; conflict/transfer flow around 1040–1160)
- **Native equivalents:** `source/actions.cpp` (`CopyRemotePath`,
  `DeleteSelectedRemotesFilesThread`, `ExtractRemoteZipThread`,
  `InstallRemotePkgsThread`, `DownloadAndInstallPkg`, `CreateRemoteFile`)

This is planned **before M6** (`copy_from_remote`, `install_url`,
`download_url`): the remote endpoints share the same client-acquisition,
download-streaming and transfer-job machinery, so building them first lets
M6 reuse it.

---

## 1. Status

- [x] **R0 — foundation** (site resolution, pooled client acquisition,
      `/__remote__/` routing, remote download streaming, transfer tracker,
      remote PKG reader) — **done** (builds clean; runtime verification
      pending — console unreachable at implementation time)
- [x] **R1 — read-only / navigation** (`list`, `disconnect`, `mkdir`,
      `rename`, `remove`, `newfile`, `getContent`, `edit`, `copy`, `move`) —
      **implemented + deployed**; curl verification pending (app not launched
      on the console yet)
- [x] **R2 — archives & package view** (`extract`, `pkg_info`, `pkg_icon`) —
      **implemented + deployed**; `extract` + copy/move/remove-dirs verified;
      `pkg_info`/`pkg_icon` blocked by the known FtpClose hang (see R2 notes).
      `download` dropped — no web UI flow uses it (decision 2026-12-24); the
      R0 RemoteDownloadState machinery stays as unused infrastructure
- [x] **R3 — install & async copy** (`install_pkg`, `copy_from_local`) —
      **implemented + deployed**; runtime verification pending (needs app
      restart after the pkg_info hang)
- **M4/M5** remain in the working tree pending runtime verification (see
  `HTTP_SERVER_PLAN.md`); this plan is independent.

All 15 supported `/__remote__/` endpoints are implemented on PS3
(`download` dropped; see R2 note).

### R0 implementation notes

- `SnapshotSite()` + `g_site_mutex` (http_server.cpp): resolves the site
  (empty → `last_site`) and copies the `RemoteSettings` under a dedicated
  lock; `/__local__/server`, `/server/select` and the `resumeFileSize`
  settings write now mutate under the same lock (ini saves stay outside it).
- `/__remote__/` routing scaffold: GET branch in `HandleGet` and a POST
  branch in `HandlePost` that dispatches **without** `g_request_mutex`
  (§5.1). All prefix paths currently answer 404 until R1–R3 fill
  `HandleRemoteGet`/`HandleRemotePost`.
- Transfer tracker: `WebTransfer` table + `NewTransferId`/`UpdateTransfer`/
  `FinishTransfer` behind `g_transfer_mutex`; `GET /__local__/transfer?id=`
  now serves `{id,name,loaded,total,state,error}` (top level, PS4 shape) and
  keeps `Failed(200, "Unknown transfer")` for unknown ids. Finished jobs are
  pruned past 32 entries.
- Remote download streaming: `RemoteDownloadState` (owns the pooled
  `shared_ptr<RemoteClient>` until MHD frees the response) +
  `RemoteDownloadReader`/`RemoteDownloadFree`; `QueueDownload` generalized to
  take reader/free callbacks. The `!SupportsRange` temp-file fallback and the
  endpoint itself land in R2.
- `INSTALLER::ExtractRemotePkg(client, path, sfo_path, icon_path)`:
  `DecryptPkgRange`/`ExtractPkgEntry` refactored onto a `PkgRangeRead` hook
  (fd-backed and client-backed readers); header validation and the
  SFO/icon walk are shared with `ExtractLocalPkg` via `ParsePkgHeader` +
  `ExtractPkgSfoIcon`. Local behavior unchanged.
- `FS::CreateTempFile(prefix)`: unique `DATA_PATH/<prefix>_<counter>` staging
  files (R1 `newfile`/`getContent`/`edit` and `CopyRemoteTree` use them).
- Recursive helpers in actions.cpp (client-parameterized, no native-UI
  globals): `DeleteRemoteTree`, `CopyRemoteTree` (Get→Put staging fallback
  for non-WebDAV clients), `CopyLocalToRemoteTree` (for R3 `copy_from_local`).

### R1 implementation notes

- All ten endpoints dispatch from `HandleRemotePost` (no request mutex);
  shared prologue `AcquireRemoteClient()` answers `Failed(200, "Unknown
  site")` / `Failed(200, "Could not connect")` and hands out an
  `AcquireShared` client that the handler owns until it returns.
- `list` answers the PS4 top-level `{site,path,entries}` shape (entries skip
  `..`, date only when `modified.year != 0`, empty size for dirs); `path`
  falls back to the site's `default_directory`.
- `remove` takes `{files,dirs}`: files via `Delete`, dirs via
  `Actions::DeleteRemoteTree`; `BadRequest("Nothing to remove")` when both
  arrays are empty, `Failed(200, "Failed to remove: ...")` otherwise.
- `newfile`/`getContent`/`edit` stage through unique `FS::CreateTempFile`
  files (PS4's fixed `remote_newfile`/`remote_edit` names would collide once
  handlers run outside the request mutex).
- `copy`/`move`: native `client->Copy`/`Move` when
  `SupportedActions() & REMOTE_ACTION_COPY` (WebDAV); otherwise the
  `CopyRemoteTree` fallback (move = copy + `DeleteRemoteTree`/`Delete`),
  with `RemoteProbeIsDir` deciding folder-ness from the listing. Empty
  folders/missing items surface as "Failed to copy/move: ..." like PS4's
  unsupported error.
- `disconnect` calls `RemotePool::ClearFor(snapshot)` only; the native
  browsing client is untouched.

### R1 runtime findings (2026-12-24, verified against the live console)

Verified working (running R1 build, Site 1 test FTP + Site 9 archive.org):
`list` (default dir + explicit path), unknown-site rejection,
`/__local__/transfer` unknown-id, `mkdir`, `newfile`, `edit`/`getContent`
round-trip (content byte-checked), `rename`, `remove` (files),
"Nothing to remove" (400), `disconnect`, local-endpoint regression.

Two client-behavior bugs found and fixed during verification:

1. **`RemoteProbeIsDir` must not trust `ListDir(item)`**: FTP's `ListDir`
   on a *file* path leaves the CWD unchanged and its `LIST` then returns the
   **parent's** siblings — a file probes as a folder and `CopyRemoteTree`
   Mkdirs the target. The probe now lists the item's **parent** folder and
   looks the name up there (the same authoritative source the browser pane
   uses); a missing item probes as a file, so the transfer fails cleanly
   without touching anything.
2. **`Rmdir(path, false)` is broken on FTP/SMB/NFS**: their recursive-walk
   implementation sends `DELE` for the `..` entry — whose path points at the
   folder itself — and fails on it ("Is a directory"). `DeleteRemoteTree`
   now finishes with `Rmdir(path, true)`: after its own walk has emptied the
   folder, the recursive branch just skips `..` and removes it.

### R2 verification status (2026-12-24, live console, Site 1 test FTP)

- `extract` **verified**: remote zip (nested entries) extracted into
  DATA_PATH, tree + file content byte-checked via `/__local__/list` +
  `getContent`, cleaned up afterwards.
- `copy`/`move` **re-verified on the fixed build** with existing destination
  folders (UI semantics): file + dir copies keep sources; file + dir moves
  remove them; tree state byte-checked. `remove` of dirs **verified** after
  the `Rmdir(path, true)` fix (stray dirs from the probe bug removed cleanly).
- `pkg_info`/`pkg_icon`: **not verified — blocked by the known FtpClose
  issue**. `ExtractRemotePkg` over the FTP client hangs the request (the app
  stops serving) after a few ranged reads; a Python replication of the exact
  TYPE/PASV/REST/RETR + early-close sequence against the test server runs
  clean, so the hang is in the PS3 client's socket handling (user-confirmed
  known issue — not investigated further). The endpoint code itself follows
  the local `/__local__/pkg_info` path 1:1 (shared staging slot +
  `g_pkg_tmp_mutex`, shared `SendPkgInfoResponse`); re-verify once the
  client issue is resolved or against a non-FTP site with a PKG on it.
  Note: `.m4test/test_retail.pkg` embeds a truncated icon name (`ICON0.P`),
  so `hasIcon` would be false for it regardless.

### R3 implementation notes

- `install_pkg` (`POST /__remote__/install_pkg`, `{site?,path,size?}`):
  collects targets with `CollectRemotePkgPaths` — the path itself when it is
  a `.pkg`, else a recursive remote folder walk (depth-capped at 8); PS3 has
  no archive-install machinery so archives are not unpacked. Each target is
  `Head`-checked for `PKG_MAGIC`; with `enable_bd` on an anonymous
  WebDAV/HTTP site the URL goes to `INSTALLER::InstallRemotePkg` (console
  package queue, as the native background path), otherwise
  `Actions::InstallPkgByDownload` (download → `DownloadRapOrRif` →
  `INSTALLER::InstallLocalPkg`, temp file removed on failure). Synchronous by
  plan decision. Errors: "Required path parameter missing",
  "No package found in this folder", "One or more file(s) failed to
  install. <targets>".
  - New client-parameterized installer helpers:
    `INSTALLER::DownloadRapOrRif(RemoteClient*, ...)` (the old signature now
    forwards with `CurrentClient()`) and
    `INSTALLER::getRemoteUrl(RemoteClient*, const RemoteSettings&, ...)`;
    `Actions::InstallPkgByDownload(RemoteClient*, ...)` (no activity globals;
    client-internal transfer progress globals are the accepted caveat).
- `copy_from_local` (`POST /__remote__/copy_from_local`,
  `{site?,items:[{path,is_dir}|path],dest,overwrite,skip}`): when
  `!overwrite`, `ProbeLocalConflicts` walks the local tree and reports
  existing remote destinations → `{id:"",conflicts:[targetPaths]}` with no
  job started; otherwise `NewTransferId` + detached `CopyJobThread` →
  `{id,conflicts:[]}` (top level, PS4 shape). The worker snapshots the site
  profile (`RemoteSettings` copy in the job) and acquires its own pooled
  client; `LocalTreeSize` precomputes `total`, `CopyLocalToRemoteJob` walks
  `Mkdir`/`Put` updating the tracker per file (skip-list honoured on
  destination paths); finish state 2 with `"Failed: <paths>"` or 1. The UI's
  `transferStatus` polls `/__local__/transfer?id=`. No cancellation (PS3 has
  no activity tracker); plain `Put` (no resumable `.part` upload yet).

### R3 verification status (2026-12-25, live console, Site 1 test FTP)

- `copy_from_local` **verified**: file copy and directory copy (`Mkdir` +
  recursive `Put`) both return `{id, conflicts:[]}`, the tracker reaches
  state 1 with loaded == total (file 30/30; dir 36/36), and the remote tree
  + file contents match exactly.
- Conflict probe **verified**: repeated copy with `overwrite:false` answers
  `{id:"", conflicts:["/ezremote_r3_test/r3_local.txt"]}`; directory probe
  reports both nested files. `overwrite:true` + `skip:[<dest path>]` starts
  the job, leaves the skipped file untouched (content check), and refreshes
  the rest.
- `install_pkg` error paths **verified**: unknown site, non-PKG `.pkg`
  ("One or more file(s) failed to install. /fake.pkg,"), and missing path
  (400). A real package install was **not** run against the console (it
  would queue/install a synthetic PKG); the download→rap/rif→install path is
  shared with the native footer flow via `InstallPkgByDownload`.
- Found + fixed during verification: a missing/non-folder path in
  `CollectRemotePkgPaths` made FTP's ListDir fallback walk the parent
  listing 8 levels deep (garbage-in only). `RemotePathExists` (parent-listing
  check, same authoritative source as the R1 probe) now returns no targets
  for a missing top-level folder; the fix was **re-verified after an app
  restart**: a missing folder answers "No package found in this folder", a
  missing `.pkg` fails cleanly (Head) with "One or more file(s) failed to
  install. /no_such.pkg,".

## 2. Decisions

| Decision | Choice |
|---|---|
| Site selection | Every `/__remote__/` call carries `site` (except `download`/`pkg_icon` query). Resolve `site` if non-empty, else `last_site`; unknown site → `Failed(200, "Unknown site")`. |
| Client connection | **Never** use `RemotePool::CurrentClient()` from an HTTP thread — it falls back to the native UI's browsing client (`remoteclient`), which is not thread-safe to share with the UI. Use `RemotePool::AcquireShared(site_settings[site])` (owned, self-releasing) per request/job. |
| Response shapes | Match PS4 exactly, including the two top-level (not `result`-wrapped) responses: `/__remote__/list` → `{site,path,entries}` and `/__remote__/pkg_info` → `{params,hasIcon}`; `copy_from_local` → `{id,conflicts}`. The UI tolerates either for list, but `request()` throws on `result.success === false`. |
| Error shape | `Failed(200, msg)` / `BadRequest(400, msg)` / `Success()` helpers already in `http_server.cpp`. |
| Long remote operations | Synchronous by plan decision (see `HTTP_SERVER_PLAN.md` §2), **except** `copy_from_local`, which is inherently async (returns a transfer id the UI polls). |
| Request mutex | `HandlePost` currently holds `g_request_mutex` across the *entire* POST handler. Remote handlers do network I/O and may run for minutes (copy/move/remove/extract/install). They must **not** hold the global request mutex across network calls, or every local POST (list, upload, settings) blocks. See §5.1. |
| Copy/Move capability | Only WebDAV implements remote `Copy`/`Move`; FTP/SMB/NFS/HTTP return "unsupported" from `RemoteClient`. Decide: mirror PS4 (call `client->Copy`/`Move`, surface "unsupported") **or** add a recursive Get+Put+Delete fallback. Recommended: implement the fallback in a helper (like PS4's `CopyRemotePath` recursion) so copy/move works on all writable clients; flag as optional if time is tight. |
| Remote PKG metadata | Port PS4's `ExtractRemotePkg` read path to PS3: header via `client->Head`, entry table/names/SFO/icon via `client->GetRange`, decrypt with the same AES-CTR / SHA-1 logic already in `installer.cpp` (`DecryptPkgRange` must be refactored to read from a client or from a fd). Shares `TMP_SFO_PATH`/`TMP_ICON_PATH` with local `pkg_info`. |
| Temp staging files | `newfile`, `getContent`, `edit` currently use fixed names (`remote_edit`, `remote_newfile`) in PS4. When remote handlers run outside the global mutex, use unique per-request temp names (`DATA_PATH "/web_remote_<seq>"` or similar) and delete them afterwards. |
| Transfer tracker | Implement a real job table (id → name/loaded/total/state/error) behind the existing `GET /__local__/transfer?id=` stub. Shared by `copy_from_local` (R3) and M6's `copy_from_remote`. |

## 3. Endpoint inventory

All paths below are prefixed `/__remote__/`. **UI** = called by the web UI,
**PS4 ref** = line in the PS4 `http_server.cpp`, **PS3 backing** = API to
build on, **C** = complexity (E/M/H).

### 3.1 Navigation / read-only

| Endpoint | UI | PS4 ref | Request → Response | PS3 backing | C |
|---|---|---|---|---|---|
| `POST list` | yes | 3597 | `{site?,path?}` → `{site,path,entries:[{name,type,size,date,rights}]}` (top-level, not `result`-wrapped) | `AcquireShared` → `ListDir(path or default_directory)`; skip `..`; format date/size like `/__local__/list` | E |
| `POST disconnect` | yes | 3671 | `{site?}` → success | `RemotePool::ClearFor(setting)` (closes idle pooled connections); leave the native UI's own connection alone unless you also want to close it | E |
| `GET download?site=&path=` | yes | 3695 | → file stream (`Content-Disposition`, `Accept-Ranges`) | `AcquireShared` held in a new download state; MHD callback calls `client->GetRange(path, buf, len, pos)`; Range handling like local `downloadFile` (206/416); fallback to temp-file download when client lacks range support | M |

### 3.2 Mutations

| Endpoint | UI | PS4 ref | Request → Response | PS3 backing | C |
|---|---|---|---|---|---|
| `POST mkdir` | yes | 3815 | `{site?,path}` → success | `client->Mkdir(path)`; errors "Missing path", "Cannot create this folder" | E |
| `POST rename` | yes | 3854 | `{site?,item,newItemPath}` → success | `client->Rename(item,new)`; "Cannot rename this item" | E |
| `POST remove` | yes | 3895 | `{site?,files:[],dirs:[]}` → success | `client->Delete` per file; recursive delete context for dirs (`Rmdir(path,true)` or a tree-walk helper using `ListDir`/`Delete`); "Failed to remove: ..."; "Nothing to remove" when both arrays are empty | M |
| `POST newfile` | yes | 3106 | `{site?,path}` → success | empty temp file + `client->Put(temp,path)` + temp delete; "Cannot create this file" | E |
| `POST getContent` | yes | 3162 | `{site?,item}` → `{result:"<text>"}` | `client->Get(temp,item)` + `FS::Load`; "Cannot read this file" | E |
| `POST edit` | yes | 3221 | `{site?,item,content}` → success | `FS::Save(temp,content)` + `client->Put(temp,item)`; "Cannot stage the edited file" / "Cannot save this file" | E |
| `POST copy` | yes | 2950 | `{site?,items:[paths],dest}` → success | `client->Copy(src, dest/basename)`; filter failures; "Failed to copy: ...". Consider recursive fallback for clients without native COPY (see §2). | M/H |
| `POST move` | yes | 3028 | `{site?,items:[paths],dest}` → success | `client->Move(src, dest/basename)` or copy+delete fallback; "Failed to move: ..." | M/H |

### 3.3 Archives & package inspection

| Endpoint | UI | PS4 ref | Request → Response | PS3 backing | C |
|---|---|---|---|---|---|
| `POST extract` | yes | 3745 | `{site?,item,destination,folderName}` → success | `FS::MkDirs(dest/folder)` + `ZipUtil::Extract(DirEntry{path=item}, folder, client.get())` (remote libarchive support already exists); failure "Failed to extract file" | M |
| `POST pkg_info` | yes | 2638 | `{site?,path}` → `{params:{},hasIcon}` (top-level) | **GAP:** port PS4 `ExtractRemotePkg`; read header/entry table/names/SFO/icon through `client->Head`/`GetRange` and reuse the PKG decryption; parse with existing `SFO::GetParams` | M/H |
| `GET pkg_icon?t=` | yes | 2705 | → `image/png` | serve `TMP_ICON_PATH` (same as local `pkg_icon`); 404 if absent | E |

### 3.4 Install & cross-endpoint copy

| Endpoint | UI | PS4 ref | Request → Response | PS3 backing | C |
|---|---|---|---|---|---|
| `POST install_pkg` | yes | 2232 | `{site?,path,size?}` → success | Read `PKGHeader` via `client->Head`; collect targets (single `.pkg` and/or walk a folder for `.pkg`s); if `canInstallRemotePkg(url)` & `enable_bd` → `INSTALLER::InstallRemotePkg(url, header)` (queues a PDB task), else `Actions::DownloadAndInstallPkg` (download to temp → `DownloadRapOrRif` → `INSTALLER::InstallLocalPkg`). Errors: "No package found in this folder", "One or more file(s) failed to install. ..." | H |
| `POST copy_from_local` | yes | 2730 | `{site?,items:[{path,is_dir}],dest,overwrite,skip}` → `{id,conflicts}` (top-level) | **Async job**. Probe remote dests when `!overwrite` → return `{id:"",conflicts:[targetPaths]}` (no job started); otherwise create a transfer id, run a pthread copying local→remote (recursive `Mkdir`+`Put`), update tracker; conflicts/skip carry destination paths. | H |

**Already present, not in scope:** `GET /version`, `GET /stop`.

## 4. Shared infrastructure (R0)

1. **`ResolveSite(const char *site)` + settings snapshot helper** (in the
   anonymous namespace, next to `JsonStr`): returns the site name
   (`last_site` when empty), looks up `site_settings`, copies the
   `RemoteSettings` briefly under a lock (`site_settings` is mutated by
   `/__local__/server` from another HTTP thread). Used by every handler.
2. **Pooled client helper** — `RemotePool::AcquireShared(settings)` returns
   a `std::shared_ptr<RemoteClient>` that releases back to the pool. Ensure
   every handler holds it only for its own work and drops it before
   returning; never touch the native `remoteclient`/`remote_settings`
   globals from an HTTP thread.
3. **Routing** — add a `/__remote__/` GET branch (before the web-asset
   fallback) and a `/__remote__/` POST branch in `HandlePost`; unknown
   paths inside the prefix stay 404. Because of §5.1, remote POSTs should
   dispatch **without** the global request mutex.
4. **Transfer tracker** — replace the `/__local__/transfer` stub with a
   real table: `std::map<std::string, WebTransfer>` (id, name, loaded,
   total, state 0 running/1 done/2 failed/3 cancelled, error), a mutex, id
   generation, a helper to finish jobs, and periodic cleanup of finished
   jobs. `followTransfer()` in the UI polls every 400 ms until `state != 0`.
5. **Remote download streaming** — `DownloadState` already streams with MHD
   callbacks and Range headers; add a variant carrying
   `std::shared_ptr<RemoteClient> + path + size` whose reader calls
   `client->GetRange(path, buf, length, pos)` (or a temp-file fallback when
   `!SupportsRange`). Hold the shared client in the state until the free
   callback runs.
6. **Remote PKG reader** — refactor `installer.cpp`'s encrypt/decrypt core
   to take a range-read callback (or add a `RemoteClient*` overload of
   `ExtractPkg`: `Head` for the 0x80 header, `GetRange` for the entry
   table/names/SFO/icon). Retain all existing validation (magic, platform,
   file count caps, offsets, SFO/PNG signatures). Expose:
   `bool INSTALLER::ExtractRemotePkg(RemoteClient *client, const std::string &path, const std::string &sfo_path, const std::string &icon_path)`.
7. **Temp-file helper** — unique names under `DATA_PATH` for concurrent
   staging (`web_remote_<counter>`), with RAII/remove. Used by `newfile`,
   `getContent`, `edit`.
8. **Recursive remote helpers** (PS3 `actions.cpp` equivalents currently
   depend on `RemotePool::CurrentClient()` and native globals) — add
   client-parameterized versions usable from HTTP threads: recursive copy
   or delete of a remote tree (`ListDir` + `Mkdir`/`Put`/`Delete`), plus a
   local→remote tree copy for `copy_from_local`.

## 5. Cross-cutting concerns

1. **Request mutex vs. long remote I/O.** `HandlePost` locks
   `g_request_mutex` for all POSTs to protect non-thread-safe local FS
   helpers/globals. A remote `copy`/`move`/`remove`/`extract`/`install_pkg`
   can take minutes and would block local UI calls (`list` is POST) and
   other requests. Plan: in `HandlePost`, detect the `/__remote__/` prefix
   and execute its handler *without* holding `g_request_mutex`; take the
   mutex only around the short local-FS staging bits (or use unique temp
   files so no lock is needed). Keep M1–M5 behavior unchanged.
2. **`site_settings` consistency.** Handlers run outside the request mutex,
   so snapshot `RemoteSettings` under a small lock (e.g. the existing
   config mutex or a dedicated settings mutex) before using it.
3. **Remote download vs. MHD lifetime.** The reader callback may run after
   the handler returns; keep the `shared_ptr<RemoteClient>` inside the
   per-response stream state (like `DownloadState` holds the fd) and
   release it in the MHD free callback. `GetRange(path, buffer, size,
   offset)` fills the buffer and returns 1/0; translate a short read or 0
   into `MHD_CONTENT_READER_END_WITH_ERROR` (returning 0 is illegal).
4. **Temp files shared between local/remote `pkg_info`.** Both use
   `TMP_SFO_PATH`/`TMP_ICON_PATH`. Keep remote `pkg_info` under a mutex
   (or at least not concurrent with local `pkg_info`) since `/pkg_icon`
   serves those paths; PS4 has the same limitation.
5. **Native UI globals.** `actions.cpp`'s remote helpers use
   `stop_activity`, `bytes_transfered`, `activity_message`, `status_message`
   and `RemotePool::CurrentClient()`. Do not call them from HTTP threads as
   is; either pass a client or set a thread-local override. `ZipUtil::Extract`
   and `ZipUtil::ZipAddPath` still touch native progress globals — same
   caveat already accepted for M4 (`HTTP_SERVER_PLAN.md` §4.2/§7).
6. **Capability differences by client type.** HTTP directory clients cannot
   mutate (Put/Delete/Mkdir unsupported), FTP/SMB/NFS implement
   `Mkdir`/`Rename`/`Delete`/`Rmdir(recursive)` but not `Copy`/`Move`;
   WebDAV implements all. Remote `copy`/`move` via native `client->Copy`
   only works on WebDAV. Decide before R1 whether to add a recursive
   Get+Put+Delete fallback (recommended) or mirror PS4's "unsupported"
   error.
7. **`copy_from_local` conflict probe semantics.** Probe all destination
   paths (recursively for dirs) with `client->FileExists`; when `overwrite`
   is false and conflicts exist, respond `{id:"",conflicts:[...]}` with no
   job. The UI then re-calls with `overwrite:true` and `skip:[destPath,...]`;
   the job skips any target path in `skip` (PS4 compares against `dest`).
8. **`install_pkg` is a long synchronous download.** Follow the PS3 native
   model (`InstallRemotePkgsThread`): queue via `InstallRemotePkg(url,header)`
   when the site can install from URL (`canInstallRemotePkg` +
   `enable_bd`), otherwise download to temp and install locally. The HTTP
   handler blocks until the download/queue finishes; do not hold the request
   mutex. Decide whether to return after queueing (PS4 returns after
   queueing to the background service) or after download.
9. **No web auth on PS3** — `/__remote__/*` is unauthenticated like
   `/__local__/*` (auth is a stub); no extra auth work.
10. **Error strings the UI surfaces** — keep PS4 wording: "Unknown site",
    "Could not connect", "Cannot create this folder", "Cannot rename this
    item", "Failed to remove: ...", "Failed to copy: ...", "Failed to move:
    ...", "Cannot create this file", "Cannot read this file", "Cannot save
    this file", "Cannot read this package", "No package found in this
    folder", "One or more file(s) failed to install. ...".

## 6. Milestones

- **R0 — foundation:** route scaffold, `ResolveSite`, pooled-client helper,
  transfer tracker + real `/__local__/transfer`, unique temp-file helper,
  remote download stream state, `ExtractRemotePkg` (with refactored PKG
  reader + SFO/PNG validation), client-parameterized recursive helpers.
  *Unblocks all endpoint work; `/__local__/transfer` is the only
  `/__local__` path in this phase, and it is required by `copy_from_local`.*
- **R1 — navigation & mutations:** `list`, `disconnect`, `mkdir`, `rename`,
  `remove`, `newfile`, `getContent`, `edit`, `copy`, `move`. Build, deploy,
  curl-verify against a configured/test site.
- **R2 — download, archives, package view:** `download`, `extract`,
  `pkg_info`, `pkg_icon`. Verify byte-identical streaming, Range 206/416,
  remote archive extraction, remote PKG decryption + SFO params + icon.
- **R3 — install & async copy:** `install_pkg`, `copy_from_local`
  (conflict probe + transfer id + tracker polling). Verify with a test PKG
  and a WebDAV/FTP test site.
- **After R3 (M6):** `/__local__/copy_from_remote` (reuses the tracker and
  recursive helpers), `install_url`, `download_url`.

## 7. Verification plan

Use the existing `.m4test/` pattern (curl + Python) and a reachable test
remote site from the console (e.g. a WebDAV/FTP server on the dev PC; a
plain HTTP server for read-only list/download/edit tests). For each phase:

- **Build:** `make` (only pre-existing warnings in `http_server.cpp` /
  `installer.cpp`), then `make upload`.
- **R1:** configure a test site; `list` returns entries and rejects an
  unknown site; mkdir/rename/remove/newfile round-trip; getContent/edit
  round-trip; copy/move (WebDAV) or documented unsupported error on other
  clients; `disconnect` clears only pooled idle connections.
- **R2:** `download` byte-identical + 206 (Range) + 416; `extract` produces
  the expected local tree; `pkg_info` on a synthetic retail + debug PKG
  (same generator as `.m4test/gen_test_pkgs.py`, served remotely) yields
  the same params as the local check, `pkg_icon` byte-compares.
- **R3:** `copy_from_local` conflict probe returns `{id:"",conflicts}` and
  no job; re-call with `overwrite`/`skip` returns `{id}`; poll
  `/__local__/transfer?id=` until state 1; verify remote tree + bytes.
  `install_pkg` queues via `InstallRemotePkg` for a URL-capable site, or
  downloads + installs; verify the task folder/PDB appears (do not trigger a
  real large install without user consent).
- **Regression:** local endpoints still work while a remote transfer runs
  (proves the mutex policy).

## 8. Risks / open questions

1. **Long remote POSTs blocking the UI** — must fix the mutex policy in R0
   (§5.1); otherwise remote copy/move/extract/install makes the local pane
   unusable while it runs.
2. **Remote PKG info** — requires the `ExtractRemotePkg` port and a reader
   refactor of the local PKG decryption; largest R2 item.
3. **Copy/Move support** — native only WebDAV; recursive fallback needed
   for FTP/SMB/NFS/HTTP upload-capable sites (decision in §2).
4. **`install_pkg`** — synchronous download can be very long; decide
   queue-vs-download and error reporting (no activity tracker on PS3).
5. **`copy_from_local`** — needs the full transfer tracker (id/progress/
   state) and conflict/skip semantics; the UI polls every 400 ms.
6. **Temp-file collisions** — fixed names (`remote_edit`, `remote_newfile`)
   are unsafe once handlers run outside the request mutex; use unique names.
7. **`/__local__/transfer` and `/__local__/copy_from_remote`** are
   `/__local__` paths: the tracker belongs to this work, `copy_from_remote`
   stays in M6.
