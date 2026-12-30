# Port Plan: switch-ezremote-client upstream series → ps3-ezremote-client

**Scope:** commit `827d3a014d716a09b8930d9e747daab5f8c6971f` ("add alldebrid/realdebrid key configs", 2026-12-29) **plus every commit after it** up to switch HEAD `d6e11e5` (2026-12-30) — 11 commits total.

**Target:** ps3-ezremote-client @ `6062b5f` (2026-12-27). Every switch commit in this series is newer than the ps3 base; none of them is present in ps3 yet.

**Status:** plan only — no source changes made. Decisions resolved 2026-12-30: **D1** remove favourites · **D2** clean up the client-type enum · **D3** relabel the web UI for PS3 · **D4** version `01.00`. D2/D3 are PS3-specific tasks beyond the switch series — see §4.

**Related doc:** the debrid-keys commit alone was analyzed in detail in [DEBRID_KEYS_PORT_PLAN.md](DEBRID_KEYS_PORT_PLAN.md); it becomes **Phase 0** of this plan (summary below, details there).

---

## 1. The commit series

| # | Hash | Date | Subject | Size | ps3 status |
|---|------|------|---------|------|------------|
| 0 | `827d3a0` | 12-29 | add alldebrid/realdebrid key configs | +206/−332 | ❌ missing (lang part already present) |
| 1 | `3414ac1` | 12-29 | port filehost classes from ps5 | +1185 (22 new files) | ❌ missing |
| 2 | `87bfcbd` | 12-30 | wireup the download_url backend | +104/−66 | ❌ missing |
| 3 | `aec7b05` | 12-30 | remove favourites | +5/−296 | ❌ feature present — removing per D1 (§4) |
| 4 | `57e543b` | 12-30 | implement parallel threads for download url | +259/−128 | ❌ missing (web part already present) |
| 5 | `25dca47` | 12-30 | allow cancellation of compress activity | +76/−25 | ❌ missing |
| 6 | `72bfab5` | 12-30 | add ability to cancell a multiple file download | +89/−24 | ❌ missing |
| 7 | `2961138` | 12-30 | update the activity messages | +60/−20 (36 files) | ❌ missing |
| 8 | `e7f51f8` | 12-30 | fix unresposive webui during downloads | +1/−1 | ❌ missing (ps3 sets no timeout at all) |
| 9 | `de7efd2` | 12-30 | remember user selection in webui | +21/−11 | ❌ missing |
| 10 | `d6e11e5` | 12-30 | update version | +1/−1 | ❌ (ps3 at 01.18) |

**Dependency order:** 0 → 1 → 2 → 4 (backend) → 5 → 6 → 7 → 8 → 9 → 10. Commit 3 (favourites) is independent and can run anywhere. Task **T1** (client types, §4.1) lands with Phase 3; task **T2** (PS3 relabel, §4.2) lands with Phase 7, which adds one of the relabelled menu items. Recommended: mirror the switch commits 1:1 in ps3 git for traceability (squash only if preferred).

---

## 2. Repo differences that shape every port

The two repos have **no shared git history** — nothing can be cherry-picked; every change is re-applied by hand. Verified differences:

| Area | switch | ps3 | Consequence |
|---|---|---|---|
| Build | CMakeLists.txt + devkitPro | Makefile + PSL1GHT, `SOURCES := source source/imgui source/clients source/pugixml source/server` with wildcard `.cpp` collection | New `source/filehost/` dir just needs adding to `SOURCES`; version bump goes in `sfo.xml`, not CMake |
| Zip creation | libarchive (`struct archive`, `archive_write_*`) | minizip-style (`zip_t`, `zip_open`/`zip_add`/`zip_close`, `-lzip`) | All zip cancellation hunks must be **adapted, not copied** |
| Lang inis | `lang/*.ini` (27) | `pkgfiles/USRDIR/langs/*.ini` (28 — adds Ryukyuan) | Different path; ps3 already has the debrid strings; new strings need both |
| Web build output | `web/dist` | `pkgfiles/USRDIR/web` (git-tracked hashed bundles, `emptyOutDir: false`) | Clean stale `index-*.*` after each rebuild |
| Package installer | none (stubs removed in 827d3a0) | **real** (`installer.cpp`, `/__local__/install`, `pkg_info`, remote install) | Skip every package-removal hunk in the series |
| Web UI labels | "Switch" wording | still says **"PS4"** (inherited from the PS4 port) | Never copy switch's renames; ps3 gets its own PS3 wording — task T2 (§4.2) |
| i18n | English-text bridge keys via generated `langs.json` | same mechanism, generated from `pkgfiles/USRDIR/langs` by `web/scripts/langs.mjs` (`npm run langs`) | New UI strings must resolve against the English table values |

**Verified ps3-side prerequisites** (evidence gathered during analysis):

- `CHTTPClient` (httpclient-ps3, `HTTP/HTTPClient.h`): `SetReferer` (:130), `EncodeUrl` (:211), `InitSession`/`SettingsFlag` (:153/:102), `HttpResponse{iCode,strBody}` (:91), `Get(url, headers, res)` (:198) — all present. ⚠️ Confirm the header the **ps3 build actually includes** has `SetReferer` (the repo copy does); if stale, rebuild httpclient-ps3 for ps3 before Phase 1.
- `HTTP_SUCCESS(x)` macro: already in ps3 `source/common.h:18` ✅ (filehost classes use it).
- DOM walk helpers `NextChildElement`/`NextElement`: free `static` functions in ps3 `source/common.h:102,112` ✅ (adapt `vimm.cpp`'s `using Util::…` declarations — ps3 matches the "PS5 style" the switch comment describes).
- `std::regex`: already used by ps3 `config.cpp`/`webdav.cpp` ✅ (filehost factory needs it).
- lexbor: linked (`-llexbor_static`) and already used by ps3 `archiveorg`/`github` clients ✅ (vimm/hshop/mediafire/1fichier HTML parsers).
- json-c: linked (`-ljson-c`) ✅; `json_object_ref.h` is a header-only RAII wrapper — copy verbatim to `source/`.
- `CACERT_FILE` defined in ps3 `config.h` ✅.
- Activity API complete: `Guard` (4-arg with defaults), `CountCurrent`, `ProgressCurrent`, `Stopped`, `Finish`, `MessageCurrent`, `CurrentId` ✅.
- `SplitHttpUrl` + `TrimSlash` (`http_server.cpp:456`) ✅.
- Web: `ezremote:unauthorized` event ✅ (`client.ts:44`), `"Cancelled"` toast string already used ✅ (`App.tsx:994`), UrlDialog **already has** the Threads field and sends `num_of_threads` ✅ — so the 87bfcbd↔57e543b web field churn nets to zero on ps3 (skip both web hunks).
- `STR_COMPRESS_FOR_DL_MSG` translations exist for all switch languages ✅ — copy values into the 27 shared ps3 inis (Ryukyuan falls back to English/default).

---

## 3. Phase-by-phase port

### Phase 0 — `827d3a0` debrid key configs  → see DEBRID_KEYS_PORT_PLAN.md

Summary: encrypted `alldebrid_api_key[64]`/`realdebrid_api_key[64]` globals in `config.{h,cpp}` (`LoadConfig`/`SaveGlobalConfig`, legacy-plaintext migration), real `hasAllDebridKey`/`hasRealDebridKey` in `HandleGetSettings` + `alldebridApiKey`/`realdebridApiKey` fields in `HandleSaveSettings` (`http_server.cpp:1203/1210/1218`), masked-button IME sections in the native settings popup (`windows.cpp:1888`, adapted to 400px popup + `OSK_PANEL_TYPE_DEFAULT`), web `Settings`/`SettingsPatch` + two password inputs in `SettingsDialog.tsx`, web rebuild. Lang work already present in ps3. **Skip:** all package-stub removals.

### Phase 1 — `3414ac1` filehost classes (+1185, all new files)

**What:** URL-resolution pipeline for file hosts. New `source/filehost/`: `filehost.{h,cpp}` (abstract `FileHost` + `getFileHost()` factory + in-memory download-URL cache), `alldebrid`, `realdebrid` (API unlock via `api.alldebrid.com` / Real-Debrid using the config keys), `1fichier`, `gdrive`, `hshop`, `mediafire`, `pixeldrain`, `vimm` (HTML parsing via lexbor), `directhost` (regex fallback). Plus `source/json_object_ref.h` (RAII json-c handle).

**Port steps:**
1. Copy all 21 files from `source/filehost/` + `source/json_object_ref.h` → ps3 `source/filehost/` + `source/`.
2. `Makefile:37` — append `source/filehost` to `SOURCES` (wildcard picks up the `.cpp` files automatically; `1fichier.cpp`'s leading digit is fine). No `INCLUDES` change needed (quoted includes resolve from `source/` and each file's own dir; `http_server.cpp` will include `"filehost/filehost.h"`).
3. Adapt `vimm.cpp`: drop the `using Util::NextChildElement; using Util::NextElement;` declarations — ps3's `common.h` provides them as free functions (same as the PS5 arrangement the switch comment references). Check the other parsers' includes the same way at compile time.
4. `alldebrid.cpp`/`realdebrid.cpp` depend on the Phase 0 config globals — build order matters.

**Risks:** lexbor API drift in the HTML parsers (compile check); `std::regex` construction per factory call is fine on ps3 (already used elsewhere).

### Phase 2 — `87bfcbd` wireup the download_url backend

**What:** makes `/__local__/download_url` actually use the FileHost pipeline; adds referer support + cancel-abort to the HTTP layer.

**Port steps:**
1. `source/clients/baseclient.h`: add `std::string referer;` member + `SetReferer()`/`GetReferer()` (apply to live `client` when set).
2. `source/clients/baseclient.cpp`:
   - `DownloadProgressCallback`/`UploadProgressCallback`: `return 0;` → `return Activities::Stopped() ? 1 : 0;` — **keep ps3's extra null-owner guard** (ps3-only pooled-transfer fix; switch doesn't have it).
   - `Connect()`: after the existing `SetCipherList`/`SetBufferSize` block, add `if (!this->referer.empty()) client->SetReferer(this->referer);` (before `Ping()`).
3. `source/server/http_server.cpp` `HandleDownloadUrl` (~:3712, currently the pre-wireup plain-URL version): replace with the FileHost flow — key-presence check (error text matches ps3's `STR_ALLDEBRID_API_KEY_MISSING_MSG` ✅), `FileHost::getFileHost(url, use_alldebrid, use_realdebrid)`, `IsValidUrl`, `GetDownloadUrl`/`GetReferer`, `SplitHttpUrl` (exists in ps3 ✅), size/range **probe** (`BaseClient::Size`/`SupportsRange`), then `UrlDownloadJob{host,path,referer,dest,total_size,resumable,retries}`; worker does resumable-or-retry download with referer. Include `"filehost/filehost.h"`.
4. **Skip** the web hunks (remove-Threads-field + `client.ts` `num_of_threads` removal): ps3's web already matches the post-57e543b state; removing then re-adding would churn.

**Verify:** the installed `httpclient/HTTPClient.h` on the ps3 include path has `SetReferer` (see §2).

### Phase 3 — `57e543b` parallel threads for download url (backend only)

**What:** refactors the parallel-download machinery to also serve plain URLs: `ParallelRequest` struct, `url_mode` workers that open their own `BaseClient` (with referer) instead of pooling site connections, per-job `retries`, new `Actions::DownloadFileParallelUrl()`; `HandleDownloadUrl` reads `num_of_threads` (clamped 1..`MAX_PARALLEL_DOWNLOAD_THREADS`) and routes >1 to the parallel path.

**Port steps:**
1. `source/actions.h` + `source/actions.cpp`: apply the `ParallelRequest` refactor. ps3's structure matches switch's pre-commit shape (`ParallelJob` :88, `ParallelPartArg` :111, `ThreadClient` :69, 7-arg `DownloadFileParallelBody` :1125) **but ps3 evolved independently** (its own multi-thread-download commits) — re-apply the refactor to ps3's actual code, don't copy switch hunks verbatim. Key points: url_mode workers must not construct the pooling `ThreadClient`; single-stream fallback per url/pooled mode; `DownloadFileParallelCurrent`/`DownloadFileParallel` build a `ParallelRequest` with `url_mode=false`.
2. `http_server.cpp`: `UrlDownloadJob.num_threads`; `UrlDownloadThread` uses `DownloadFileParallelUrl` when `>1`; `HandleDownloadUrl` parses `num_of_threads`.
3. The server-types-array hunk (FTP/SMB/WebDAV/NFS/"HTTP server"/"Unknown", dropping SFTP/Google Drive) is **not applied standalone** — per decision D2 it lands together with the full enum cleanup in task **T1 (§4.1)**, keeping array, enum, and all ps3 usage sites consistent.
4. **Skip** the web hunks and `langs.overrides.json` churn (generated; ps3 already has the Threads field + sends `num_of_threads`).

### Phase 4 — `aec7b05` remove favourites (D1: remove — confirmed)

**What (switch):** deletes the favourites feature — `favorite_urls` global + `CONFIG_FAVORITE_URLS`/`MAX_FAVORITE_URLS` + `SaveFavoriteUrl` + load loop (`config.*`), `HandleFavorites`/`HandleSaveFavorite`/`RemoveFavorite` + 3 routes (`http_server.cpp`), `Favorite`/`listFavorites`/`saveFavorite`/`removeFavorite` (`client.ts`), `FavoritesDialog.tsx`.

**ps3 state:** same backend pieces exist (`config.h/cpp`, `http_server.cpp` favorites routes ~:3927, `client.ts:243-251`, `components/FavoritesDialog.tsx`) — **but `FavoritesDialog` is already orphaned**: nothing in `App.tsx` imports it, and the native UI never touches `favorite_urls`. So removal on ps3 is pure cleanup with no UI impact.

**Decision D1: REMOVE.** Concrete ps3 deletion list:

- `config.h`: `CONFIG_FAVORITE_URLS`, `MAX_FAVORITE_URLS`, `extern char favorite_urls[...]`, the `SaveFavoriteUrl` declaration.
- `config.cpp`: the `favorite_urls` global, its load loop in `LoadConfig`, and `SaveFavoriteUrl()`.
- `http_server.cpp`: `HandleFavorites`, `HandleSaveFavorite`, `HandleRemoveFavorite` + the three routes (`/__local__/favorites`, `/favorites/save`, `/favorites/remove`, ~:3927).
- `web/src/api/client.ts`: `Favorite` interface + `listFavorites`/`saveFavorite`/`removeFavorite`.
- Delete `web/src/components/FavoritesDialog.tsx` (orphaned — nothing imports it).
- Old `[favorite_urls]` sections in existing `config.ini` are ignored (no migration; switch didn't migrate them either).

### Phase 5 — `25dca47` allow cancellation of compress activity

**What:** cancelled compress/extract report `{"cancelled": true}` instead of plain success; `/__local__/activities/cancel|clear` dispatch moves **before** `g_request_mutex` so cancel stays reachable while a long handler holds the mutex; zip writer gains a mid-file cancel check.

**Port steps:**
1. `http_server.cpp`: add `SuccessCancelled()` helper (next to `Success` :222); `HandleCompress` cancel paths (mid-loop + trailing) and `HandleExtract` cancel path → `SuccessCancelled` (ps3 currently returns `Success` — verified).
2. Move the `activities/cancel` + `activities/clear` dispatch above the `pthread_mutex_lock(&g_request_mutex)` (ps3 has them inside the locked section, ~:3946).
3. `zip_util.cpp` — **adapt to minizip**: add an `Activities::Stopped()` check inside `ZipAddFile`'s read loop (keep written bytes, return 1 so callers take their cancel paths); ps3's `ZipAddPath` already breaks its walk on `Stopped()` ✅. (Switch's `closedir` leak fix has no ps3 counterpart — its `ZipAddPath` recursion already closes properly; verify while editing.)
4. Web: `client.ts` `extract`/`compress` → `Promise<boolean>` (read `result.cancelled`); `App.tsx` extract/compress handlers → `notify("Cancelled", "info")` instead of success toast (string already in use ✅).

### Phase 6 — `72bfab5` cancel multiple-file download

**What:** `HandleDownloadMultiple` (the stream-a-zip-to-browser endpoint) becomes a tracked, cancellable activity: `Guard`, per-item `Stopped()` break + `CountCurrent(i, len)` ("Cancelled 3/5"), cancel → discard partial zip + `Failed("Cancelled")`; web gains `downloadToBlob()` (fetch-based: 401 → `ezremote:unauthorized`, JSON error envelope → `ApiError`, else blob-save) and `downloadSelection` uses it for multi-file.

**Port steps:**
1. `http_server.cpp` `HandleDownloadMultiple` (~:1680): add the Guard around zip creation (fail() on `zip_open` failure), per-item cancel check + counts, cancel → `zip_close` + `FS::Rm(zip_path)` + `Failed(connection, MHD_HTTP_OK, "Cancelled")` — **minizip adaptation** (`zip_close`, no `archive_write_free`); Guard must end after `QueueDownload` queues the streamed response (same function scope — mirrors switch's comment). Note the deliberate difference from Phase 5: compress **keeps** the partial archive on cancel; download-multiple **discards** it.
2. Web: add `downloadToBlob` to `client.ts` (ps3's `request()` already dispatches `ezremote:unauthorized` ✅ — match that pattern); switch `downloadSelection`'s multi-file branch to `void run("Downloading…", …)` + `downloadToBlob(api.downloadMultipleUrl(...), "ezremote-client.zip")`.

### Phase 7 — `2961138` activity messages + zip path fixes

**What:** new activity message for the download-zip phase; `TrimSlash` on collected items; `ZipAddPath` filename_start `:1` → `:0`; `ZipAddFolder` bounds guard (`>=`); web: single **folder** selection now goes through the zip endpoint (`${name}.zip`), folder context-menu gains a Download item.

**Port steps:**
1. Native lang: add `STR_COMPRESS_FOR_DL_MSG` ("Compressing items into zip for download") — `lang.h` FUNC list (append after the last entry) + `lang.cpp` table + `LANG_STRINGS_NUM` 183→184; add the key to all 27 ps3 inis in `pkgfiles/USRDIR/langs/` **copying switch's per-language values** (verified present for all; Ryukyuan: leave out → English fallback, or translate). Then `cd web && npm run langs` to regenerate `langs.json` (commit the regenerated file).
2. `http_server.cpp`: download-multiple Guard message → `STR_COMPRESS_FOR_DL_MSG`; `TrimSlash()` on items in both `HandleDownloadMultiple` and `HandleCompress`; download-multiple `ZipAddPath(..., : 1)` → `: 0` (ps3's compress already uses `: 0`).
3. `zip_util.cpp` `ZipAddFolder`: add the `filename_start >= path.length()` guard (ps3's `path.substr(filename_start)` is currently unguarded — trailing-slash items would throw).
4. Web `App.tsx` `downloadSelection`: `hasDir` check — single non-dir → direct file download; otherwise zip endpoint with name `${name}.zip` (single dir) / `"ezremote-client.zip"` (multi); folder context menu gains the Download item, labelled **"Download from PS3"** (task T2, §4.2).

### Phase 8 — `e7f51f8` fix unresponsive webui during downloads

**What:** `MHD_OPTION_CONNECTION_TIMEOUT` 15 → 90 (switch). **ps3 sets no connection timeout at all** (MHD default 30s) — same class of problem (browser polls die while a long handler holds the request mutex).

**Port:** add `MHD_OPTION_CONNECTION_TIMEOUT, (unsigned int)90,` to ps3's `MHD_start_daemon` options (`http_server.cpp:4039-4044`, before `MHD_OPTION_END`). Verify on hardware that the activities dialog stays responsive during a long download.

### Phase 9 — `de7efd2` remember user selection in webui

**What:** UrlDialog persists `maxRetries` + `numThreads` alongside the debrid choice in `localStorage` (`ezremote.urlOptions`).

**Port:** clean small port to ps3's `App.tsx` (~:2485): `loadUrlOptions()` returns `{debrid, maxRetries, numThreads}` with typed parsing + defaults (`""`, `"2"`); `useState(() => loadUrlOptions().…)` initializers; the persist effect writes all three with deps `[debrid, maxRetries, numThreads]`. ps3's dialog already has both fields ✅.

### Phase 10 — `d6e11e5` update version

**Port (decision D4 = `01.00`):** set `sfo.xml` `APP_VER` and `VERSION` (both currently `01.18`) to `01.00` — a deliberate reset for this port series. No CMake analogue.

---

## 4. Decisions (resolved 2026-12-30) and PS3-specific tasks

- **D1 — Favourites:** ✅ remove — Phase 4 list above.
- **D2 — Client types:** ✅ clean up the enum now — task T1 (§4.1), landed with Phase 3.
- **D3 — Labels:** ✅ relabel for PS3 — task T2 (§4.2), landed with Phase 7.
- **D4 — Version:** ✅ `01.00` — Phase 10.

### 4.1 Task T1 — client-type cleanup (D2)

Verified facts that make this safe:

- `setting->type` is **derived from the URL scheme on every load** (`CONFIG::SetClientType`, `config.cpp:157-191`) and never written to `config.ini` → **no config migration needed**.
- The client factory `Actions::CreateRemoteClient` matches on **URL scheme**, not on the enum: `sftp://` and `https://drive.google.com` sites already get `nullptr` (no client) today — the SFTP/GOOGLE enum entries are display/UI-only.
- In the target order, `CLIENT_TYPE_HTTP_SERVER` stays at index **4**, so `ServersDialog.tsx:79` (`profile?.type === 4`) and the http_server types array stay index-aligned.

Steps:

1. `source/clients/remote_client.h`: enum → `CLIENT_TYPE_FTP, CLIENT_TYPE_SMB, CLIENT_TYPE_WEBDAV, CLIENT_TYPE_NFS, CLIENT_TYPE_HTTP_SERVER, CLIENT_TYPE_UNKNOWN` (switch's order; also fixes the `CLINET_TYPE_UNKNOWN` typo).
2. `source/config.cpp` `SetClientType`: drop the `sftp://` and `https://drive.google.com` branches (they fall through to `CLIENT_TYPE_UNKNOWN`, matching today's real behaviour); update the fallback spelling.
3. `source/windows.cpp`: remove the two `CLIENT_TYPE_GOOGLE` UI branches (:376 server-button width, :436 password-label hide). Side effect: a google-drive site profile would now show the password label — cosmetic, for a site type that can't connect anyway.
4. `source/server/http_server.cpp` types array (~:1312): → `FTP, SMB, WebDAV, NFS, HTTP server, Unknown` (6 entries, enum-aligned).
5. Sweep: grep for remaining `CLIENT_TYPE_SFTP`/`CLIENT_TYPE_GOOGLE`/`CLINET_TYPE` references; verify ServersDialog site create/edit still round-trips (the type is derived console-side from the URL).

### 4.2 Task T2 — relabel web UI for PS3 (D3)

Verified facts:

- The only user-facing "PS4" strings are four context-menu labels in `web/src/App.tsx` (:1118, :1121, :1122, :1153): "Upload to PS4" ×3, "Download from PS4" ×1.
- Their translations live **only** in `web/src/langs.overrides.json` (the web-only layer merged by `web/scripts/langs.mjs`; ~28 languages × 2 keys `STR_WEB_UPLOAD_TO_PS4`/`STR_WEB_DOWNLOAD_FROM_PS4`). The console inis contain **zero** "PS4" strings, and the native UI has none.

Steps:

1. `App.tsx`: the four labels → "Upload to PS3" / "Download from PS3".
2. `langs.overrides.json`: rename the two keys to `STR_WEB_UPLOAD_TO_PS3`/`STR_WEB_DOWNLOAD_FROM_PS3` and token-swap `PS4`→`PS3` in every language's value (mechanical: FR "Envoyer vers la PS4" → "Envoyer vers la PS3", DE "Auf PS4 hochladen" → "Auf PS3 hochladen", …); English values become "Upload to PS3"/"Download from PS3" — these are the i18n bridge keys.
3. The Phase 7 folder context-menu Download item uses "Download from PS3".
4. Regenerate: `cd web && npm run langs` → commit the updated `langs.json`.
5. Leave `web/src/lib/controller.ts` (`PS4_BROWSER` UA regex) **functionally unchanged** — it detects the PS4 browser UA for the controller-only interface; the PS3 browser UA doesn't match, so PS3 and other browsers get the standard interface (as today). Optional cosmetics: rename that constant/comment, and reword the "PS4 browser" comments in `App.tsx`/`FileTable.tsx` platform-neutrally — say the word if you want those touched.

---

## 5. Build & verification

**Per phase:**
- Native: `make` (PSL1GHT cross-compile) must stay clean; PS3 binary size will grow with the filehost classes (~+1200 lines) — watch for link/size issues.
- Web phases (0, 5, 6, 7, 9): `cd web && npm run build` (`tsc -b` type-check + vite); after any ini change also `npm run langs`; then **delete stale hashed `index-*.*`** from `pkgfiles/USRDIR/web` (git-tracked; `emptyOutDir: false` leaves old ones) and commit the new bundle.
- Hardware checkpoints: `make pkg` / `make upload`.

**End-to-end checklist:**
- [ ] Set an AllDebrid key natively (masked `********`, persists encrypted in `config.ini`); web settings shows "(stored)".
- [ ] Download an AllDebrid/Real-Debrid URL from the web UI → resolves and downloads; missing key → the "API Key needs to be configured" message.
- [ ] Download a plain URL, a Vimm/hshop/mediafire/1fichier/pixeldrain/gdrive link → works via the factory.
- [ ] URL download with Threads > 1 → parallel partitions land correctly; cancel mid-download stops it.
- [ ] Cancel a multi-file zip download → "Cancelled 3/5"-style count, partial zip discarded, toast instead of a corrupt download; single-folder download produces `<name>.zip`.
- [ ] Cancel compress/extract → "Cancelled" toast; partial compress archive kept on disk; activities dialog stays responsive (cancel/clear reachable during long handlers; 90s timeout).
- [ ] UrlDialog remembers debrid choice + retries + threads across opens.
- [ ] (T1) Servers dialog lists the 6 cleaned-up types; editing/saving an HTTP site still works (`type === 4`); `sftp://`/google-drive profiles behave as Unknown/error (same as today).
- [ ] (T2) Context-menu labels read "Upload to PS3"/"Download from PS3" and render translated (e.g. French) in the web UI.
- [ ] (D4) Package reports version `01.00` (sfo).
- [ ] (D1) no favourites references remain; app boots with an old `config.ini` containing `[favorite_urls]`.

---

## 6. Explicitly out of scope

- Every package-related removal in the series (switch has no installer; ps3 does): `HandleInstall`/`pkg_info`/`pkg_icon`/remote-install stubs, `client.ts` package functions, `PackageInfoDialog`, related `FileTable`/`Icon`/`format.ts`/`ServersDialog` cleanups.
- httpclient-ps3 library changes — only rebuild/reinstall it if the installed header lacks `SetReferer` (§2).
- Key-length limit (63 chars) — same as switch; flagged in DEBRID_KEYS_PORT_PLAN.md §6.
