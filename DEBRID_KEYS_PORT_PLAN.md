# Port Plan: AllDebrid / Real-Debrid API Key Configs

**Source commit:** `827d3a014d716a09b8930d9e747daab5f8c6971f` — "add alldebrid/realdebrid key configs"
(switch-ezremote-client, 2026-12-29, 47 files, +206/−332)

**Target:** ps3-ezremote-client @ `6062b5f`

**Status:** plan only — no changes made yet.

---

## 1. What the source commit does (Switch)

Adds stored, encrypted AllDebrid/Real-Debrid API key configuration:

1. **Config persistence** — two new 64-byte globals (`alldebrid_api_key`, `realdebrid_api_key`) stored under `[Global]` in `config.ini`, encrypted with the same cipher used for site passwords. On load, a stored value that fails to decrypt is treated as legacy plaintext and re-encrypted on the way back out. On save, keys are encrypted; an empty key clears the stored value.
2. **HTTP API** — `GET /__local__/settings` reports real `hasAllDebridKey`/`hasRealDebridKey` booleans (was hardcoded `false`); `POST /__local__/settings` accepts `alldebridApiKey`/`realdebridApiKey` fields (field absent → keep stored key; empty string → clear it).
3. **Native ImGui settings popup** — AllDebrid and Real-Debrid sections, each with a masked `********` button that opens the on-screen keyboard (IME) and edits the decrypted global in place.
4. **Language strings** — `STR_ALLDEBRID`, `STR_REALDEBRID`, `STR_API_KEY` added to the native string table and to all 27 `lang/*.ini` files.
5. **Web UI** — `Settings`/`SettingsPatch` types extended, two password inputs added to the settings dialog ("(stored)" suffix, blank keeps the stored key), dist bundles rebuilt.
6. **(Switch-only)** — removed package-operation stub endpoints and the web package UI. **Not applicable to PS3 — see §4.**

Note: at this commit the keys are only *stored and edited*. Actual debrid download wiring came in later Switch commits (`3414ac1` "port filehost classes from ps5", `87bfcbd` "wireup the download_url backend") — out of scope here, see §6.

---

## 2. Current PS3 state (what already exists)

| Piece | PS3 status |
|---|---|
| Native lang strings | ✅ Already present: `STR_ALLDEBRID`, `STR_API_KEY`, `STR_REALDEBRID`, plus `STR_ALLDEBRID_API_KEY_MISSING_MSG` (`source/lang.h:158-166`, `source/lang.cpp:166-174`, `LANG_STRINGS_NUM 183`) |
| Console lang inis | ✅ All 27 files in `pkgfiles/USRDIR/langs/` already contain all three strings (verified 27/27) |
| Web `langs.json` | ✅ In sync (generated from the same inis via `web/scripts/langs.mjs`, `npm run langs`); English bridge entries exist for `AllDebrid`, `API Key`, `Real-Debrid`, `(stored)`, `unchanged`, `empty` |
| Config storage | ❌ No `alldebrid_api_key`/`realdebrid_api_key` anywhere (`Encrypt`/`Decrypt` helpers exist at `source/config.cpp:90-118`; web-password pattern at `:121-146`) |
| HTTP settings endpoints | ❌ `hasAllDebridKey`/`hasRealDebridKey` hardcoded `false` (`source/server/http_server.cpp:1203,1210`); `HandleSaveSettings` (`:1218`) has no key fields |
| Native settings UI | ❌ No debrid section in the settings popup (`source/windows.cpp:1888`) |
| Web settings UI | ❌ No key inputs in `web/src/components/SettingsDialog.tsx`; no fields in `Settings`/`SettingsPatch` (`web/src/api/client.ts`) |
| Debrid download usage | ⚠️ Web `UrlDialog` already sends `use_alldebrid`/`use_realdebrid` to `/__local__/download_url` (`web/src/App.tsx:1505`), but the backend explicitly ignores them (`source/server/http_server.cpp:3712` comment). Same as Switch at this commit — keys stored only. |

**Conclusion:** the lang work of the commit is already done in PS3 (even richer). The port reduces to: config persistence → HTTP endpoints → native UI → web UI → rebuild.

---

## 3. Changes to port (file by file)

### 3.1 `source/config.h`
- After the `CONFIG_HTTP_SERVER_WEB_PASSWORD` define (~line 48), add:
  ```c
  // Debrid API keys, stored encrypted under [Global] like the site passwords.
  #define CONFIG_ALLDEBRID_API_KEY "alldebrid_api_key"
  #define CONFIG_REALDEBRID_API_KEY "realdebrid_api_key"
  ```
- Next to the other extern globals (~line 140, near `temp_folder`), add:
  ```c
  // Debrid API keys: decrypted in memory, encrypted in config.ini.
  extern char alldebrid_api_key[64];
  extern char realdebrid_api_key[64];
  ```

### 3.2 `source/config.cpp`
- Define the globals next to `temp_folder` (line 42):
  ```c
  char alldebrid_api_key[64];
  char realdebrid_api_key[64];
  ```
- In `CONFIG::LoadConfig()` (line 193), after the `show_activity_dialog`/`temp_folder` reads (~line 239), add the Switch commit's load blocks for both keys: `ReadString` → `Decrypt` (failure ⇒ treat stored value as legacy plaintext) → copy into the global → `Encrypt` → `WriteString` back.
- In `CONFIG::SaveGlobalConfig()` (line 393), before `WriteIniFile`, add: encrypt each non-empty key and `WriteString(CONFIG_GLOBAL, …)`; empty key ⇒ write empty string (clears).

### 3.3 `source/server/http_server.cpp`
- `HandleGetSettings`:
  - Line 1203: `json_object_new_boolean(0)` → `json_object_new_boolean(strlen(alldebrid_api_key) > 0)`
  - Line 1210: same for `realdebrid_api_key` / `hasRealDebridKey`.
- `HandleSaveSettings` (line 1218): after the `compressedFilePath` block (~line 1230), add (mirrors Switch):
  ```cpp
  // Debrid API keys: an absent field keeps the stored secret, an empty
  // string clears it. SaveGlobalConfig() below persists them encrypted.
  if (JsonGet(body, "alldebridApiKey") != nullptr) { … snprintf(alldebrid_api_key, …) }
  if (JsonGet(body, "realdebridApiKey") != nullptr) { … snprintf(realdebrid_api_key, …) }
  ```
  The existing `CONFIG::SaveGlobalConfig()` call at the end then persists them.
- **Keep all package endpoints** (see §4).

### 3.4 `source/windows.cpp` — native settings popup
- In the settings popup (`BeginPopupModal(lang_strings[STR_SETTINGS])`, line 1888), insert after the "parallel downloads" field (~line 2040) and **before** the Close button: an `STR_ALLDEBRID` section and an `STR_REALDEBRID` section, each: colored header + separator, `STR_API_KEY` label, and a button showing `********##alldebrid_api_key` when a key is set (else `##alldebrid_api_key`), which on click runs the standard IME flow.
- **Adaptations for PS3 (do not copy Switch code verbatim):**
  - IME call uses PS3's API: `Dialog::initImeDialog(lang_strings[STR_API_KEY], alldebrid_api_key, 63, OSK_PANEL_TYPE_DEFAULT, 50, 50)` + `ResetImeCallbacks(); ime_single_field = …; ime_field_size = 63; ime_callback = SingleValueImeCallback; gui_mode = GUI_MODE_IME;` — same pattern as the connection window's password field (`windows.cpp:~446`), **not** Switch's `SwkbdType_All`.
  - Popup geometry differs: PS3 popup is 400 px wide (`SetNextWindowSizeConstraints(ImVec2(400, 80), ImVec2(400, 500))`) vs Switch's 680 px. Use PS3 field placement (`SetCursorPosX(posX + 290)` + `ImVec2(95, 0)` button, like resume-size/retries fields) instead of Switch's `posX + 460` / `ImVec2(200, 0)`.
  - **Height risk:** the popup has `ImGuiWindowFlags_NoScrollbar` and a 500 px max height; adding ~6 rows may clip. Likely need to raise the max-height constraint (e.g. to ~620) and verify on hardware.
  - **No checkbox move needed:** the Switch commit relocated the "show activities dialog" checkbox; on PS3 it already sits in the Global section — leave it.
  - The Close button already calls `CONFIG::SaveGlobalConfig()` (~line 2046), so IME-edited keys persist on close, matching Switch behavior.

### 3.5 `web/src/api/client.ts`
- `Settings` interface: add `hasAllDebridKey: boolean;` and `hasRealDebridKey: boolean;`
- `SettingsPatch`: omit the two `has*` flags from the patchable fields and add:
  ```ts
  /** Omit to keep the stored key; an empty string clears it. */
  alldebridApiKey?: string;
  realdebridApiKey?: string;
  ```
- **Keep** `install`, `pkgInfo`, `remotePkgInfo`, `installRemotePackage` (Switch deleted them; PS3 supports packages — see §4).

### 3.6 `web/src/components/SettingsDialog.tsx`
- Add state: `const [allDebridKey, setAllDebridKey] = useState(""); const [realDebridKey, setRealDebridKey] = useState("");`
- In `save()`, extend the `api.saveSettings({...})` payload:
  ```ts
  // Omitted when blank so the console keeps the stored keys.
  alldebridApiKey: allDebridKey || undefined,
  realdebridApiKey: realDebridKey || undefined,
  ```
- In the **"Downloads"** section (after the "Max retries and parallel download threads…" paragraph — same anchor as the Switch commit), add a two-column grid with two `type="password"` `Field`s:
  - Label: **adapt to PS3 i18n.** Switch used `t("AllDebrid API key")`, but PS3's `langs.json` is keyed by the English *values* of the ini `STR_*` entries, and no single entry reads "AllDebrid API key". Compose from existing resolvable strings instead: `` `${t("AllDebrid")} ${t("API Key")}${settings.hasAllDebridKey ? ` ${t("(stored)")}` : ""}` `` (all six pieces verified present in the English table: `STR_ALLDEBRID`, `STR_API_KEY`, `STR_REALDEBRID`, `STR_WEB_STORED`, `STR_WEB_UNCHANGED`, `STR_WEB_EMPTY`).
  - Placeholder: `settings.hasAllDebridKey ? t("unchanged") : t("empty")` (same for RealDebrid).
- No `langs.json`/ini regeneration needed — strings already exist. (Re-run `npm run langs` only if inis change.)

### 3.7 Rebuild & packaging
1. `cd web && npm run build` (runs `tsc -b && vite build`) → emits hashed `index-*.js` / `index-*.css` / `index.html` into `pkgfiles/USRDIR/web` (`emptyOutDir: false`, so images/favicon survive).
2. **Remove stale hashed bundles** from `pkgfiles/USRDIR/web` — they are git-tracked in this repo and old `index-*.*` files would otherwise accumulate (the Switch commit replaced them in `web/dist`). Keep `favicon.ico`, `images/`, and only the new hashed files + `index.html`.
3. Native build: `make` (PS3 cross-compile; requires the ps3 toolchain as used by the existing Makefile). Then `make pkg` / `make upload` for on-device testing.

---

## 4. Do NOT port (Switch-specific parts of the commit)

The Switch client has no package installer, so the commit deleted package plumbing. **PS3 has a real installer (`source/installer.cpp`, `rifrap.cpp`, `pkg_header.h`, `sfo.cpp`) — all of this stays:**

- `http_server.cpp`: `HandleInstall`, `HandlePkgInfo`, `HandlePkgIcon`, `HandleRemotePkgInfo`, `HandleRemotePkgIcon`, `HandleRemoteInstallPkg`, `HandleRemoteGet`, and their route registrations (`/__local__/install`, `/__local__/pkg_info`, `/__local__/pkg_icon`, `/__remote__/pkg_info`, `/__remote__/install_pkg`, the `/__remote__/` GET branch).
- `web/src/api/client.ts`: `install()`, `pkgInfo()`, `remotePkgInfo()`, `installRemotePackage()`, `PackageInfo`/`RemotePkgInfo` types.
- `web/src/App.tsx`: `PackageInfoDialog` removal (PS3 keeps `components/PackageInfoDialog.tsx`).
- `web/src/components/FileTable.tsx`, `Icon.tsx`, `lib/format.ts`, `ServersDialog.tsx` package-related cleanups.
- `lang/*.ini` + `lang.cpp`/`lang.h` changes — PS3 already has equivalent (and extended) coverage; `LANG_STRINGS_NUM` differs (183 vs 156). Do not touch.
- `windows.cpp` checkbox relocation — PS3 layout differs (see §3.4).
- `web/dist` bundles — regenerate, never copy (different app, different build).

---

## 5. Verification checklist

**Native (on hardware or emulator):**
- [ ] Settings popup shows AllDebrid and Real-Debrid sections; popup content is not clipped (check the 500 px height constraint).
- [ ] Tapping a key button opens the on-screen keyboard; typed value shows as `********` after close.
- [ ] `config.ini` stores the keys **encrypted** (grep the file for the plaintext key must fail; compare format with the stored site password).
- [ ] Restart the app → keys persist and stay masked.
- [ ] Clearing a key (delete all input via keyboard) persists as empty.

**Web UI:**
- [ ] `GET /__local__/settings` returns `hasAllDebridKey`/`hasRealDebridKey: true` after a key is set natively.
- [ ] Settings dialog shows the "(stored)" suffix and "unchanged" placeholder when a key exists; blank input keeps the stored key (payload omits the field).
- [ ] Saving a new key from the web UI updates it; `hasAllDebridKey` flips correctly after save.
- [ ] Labels render translated in a non-English language (e.g. French "Clé API").

**Build:**
- [ ] `make` compiles clean; `npm run build` (tsc) type-checks clean.
- [ ] No stale duplicate `index-*.js`/`*.css` left in `pkgfiles/USRDIR/web`.

---

## 6. Out of scope / follow-ups (for later)

- **Keys are stored but unused after this port** — identical to Switch at `827d3a0`. To make debrid downloads actually work, port the follow-up Switch commits:
  - `3414ac1` — "port filehost classes from ps5"
  - `87bfcbd` — "wireup the download_url backend" (teaches `/__local__/download_url` to resolve debrid links; PS3's handler at `http_server.cpp:3712` currently ignores `use_alldebrid`/`use_realdevid` even though the web `UrlDialog` already sends them, `App.tsx:1505`).
- PS3's native lang already contains `STR_ALLDEBRID_API_KEY_MISSING_MSG` ("To use this function, an API Key needs to be configured…") — currently unused; it will be needed by the native debrid download path when that lands.
- **Key length caveat:** 64-byte buffer ⇒ 63 usable characters (same limit Switch chose). Real-Debrid/AllDebrid keys normally fit, but if a longer key ever appears, both clients need a larger buffer + config migration. Flagged, not acted on.
- Config compatibility: new optional `[Global]` keys only; no `CONFIG_VERSION` bump needed (old clients simply ignore them; the load path handles legacy plaintext per the commit's migration logic).

---

## 7. Suggested commit shape

One commit, mirroring the source: `add alldebrid/realdebrid key configs`
— `source/config.{h,cpp}`, `source/server/http_server.cpp`, `source/windows.cpp`,
`web/src/api/client.ts`, `web/src/components/SettingsDialog.tsx`, rebuilt `pkgfiles/USRDIR/web` bundles.