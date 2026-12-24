# E-Paper News Reader v3 (ESP32-S3 + GCS + Cloud Run)

An offline-first, text-only Japanese e-paper news reader built for the **Waveshare ESP32-S3 + 3.97" EPD HAT**, paired with a stateless **Google Cloud Run Jobs** nightly batch pipeline, a private **Google Cloud Storage (GCS)** JSON store, and a scale-to-zero **Cloud Run Sync API** authenticated with a static Bearer token (**no Google Drive, no OAuth2**).

## Core Design Constraints

- **1bpp only, no images, no 2bpp grayscale**: Speed and responsiveness take priority over visual richness.
- **Deep-reading commute volume**: Targets **24–30 rich articles/day** with **10–18 detailed Japanese paragraphs** (~200–500 JP chars each, easily 10+ portrait pages on the 3.97" EPD), designed for a ~1-hour commute.
- **Edge-side layout & Japanese Kinsoku (禁則処理)**: All UTF-8 decoding, line wrapping, Japanese Kinsoku (行頭禁則 / 行末禁則), and pagination run locally in pure C on the ESP32-S3. Users can switch **portrait/landscape** and **2 discrete bitmap font sizes (`pref_font_scale`: `1` | `2`)** instantaneously without re-fetching from the cloud.
- **Fast offline triage**: List (with Japanese category badges `[物理]`, `[工作]`, `[横浜]`, `[AI]`, `[追跡]`) -> Reader -> Star toggle with immediate local partial/region e-paper feedback.
- **Stateless GCS JSON store (no DB, no Google Drive / OAuth2)**: A private GCS bucket (`gs://espresso-server-esp-reader`) holds three auditable JSON files (`digest_latest.json`, `device_state.json`, `topics_watch.json`) protected by `if_generation_match` optimistic concurrency.
- **Cross-media Japanese digest**: Google News RSS Search fetches both English and Japanese sources across 4 core categories (`physics`, `maker`, `yokohama`, `ai_google`) plus dynamic `watch` queries, and Gemini translates and summarizes every article into clear Japanese.
- **Bounded star-to-topic loop**: Starring an article promotes its tags with hard caps (`max_active_topics`, `max_new_per_run`) to generate dynamic `watch` queries; removing a star immediately stops boosting and removes the corresponding topic on the next batch run.
- **Extensible channels**: MVP delivers `"channel": "news"`, with schema support for `"dev_changelog"`, `"longform"`, and `"field_notes"`.

---

## Monorepo Layout

```text
epaper-news-reader/
├── .gitignore                                 # Ignores build/test binaries, __pycache__, .env, secrets
├── README.md                                  # v3 architecture, contract, controls, timeline, verification plan
├── schemas/                                   # JSON Schema (Draft 2020-12) contract & validator
│   ├── digest_latest.schema.json              # Cloud -> Device daily text-only digest (with category enum)
│   ├── device_state.schema.json               # Device -> Cloud stars, read state, display prefs
│   ├── topics_watch.schema.json               # Cloud topic watch loop (bounded expansion & decay)
│   ├── validate_schemas.py                    # Host-runnable validator + positive/negative tests
│   └── examples/
│       ├── digest_latest.example.json         # Realistic Japanese digest across all 5 categories
│       ├── device_state.example.json          # Realistic device state example
│       └── topics_watch.example.json          # Active, decayed, and unstarred/removed topics
├── batch/                                     # Cloud Run Job (esp-reader-nightly, Python 3.12)
│   ├── Dockerfile
│   ├── requirements.txt
│   ├── DEPLOY.md                              # Cloud Run Job + Scheduler + GCS/Secret Manager setup
│   ├── src/
│   │   ├── main.py                            # CLI entrypoint (`--dry-run` / local store / GCS)
│   │   ├── fetcher.py                         # Google News RSS Search (JP + EN) + category balancing
│   │   ├── summarizer.py                      # Gemini API (`google-genai`) Japanese translation & summary
│   │   ├── topics.py                          # Star-to-topic promotion, decay, immediate unstar removal
│   │   └── gcs_store.py                       # GCS JSON I/O (`if_generation_match`) + LocalDirectoryStore
│   └── tests/                                 # Python unit tests (GCS/local store, RSS, topics, schemas)
├── sync_api/                                  # Cloud Run Service (esp-reader-sync, Python 3.12, scale-to-zero)
│   ├── Dockerfile
│   ├── requirements.txt
│   ├── src/
│   │   └── app.py                             # FastAPI Bearer-auth API (`GET /healthz`, `GET /v1/digest`, `PUT /v1/state`)
│   └── tests/
│       └── test_sync_api.py                   # Unit tests (auth, 200/304 ETag & since_revision, 409 conflict)
└── firmware/                                  # ESP-IDF C firmware (ESP32-S3 + 3.97" 1bpp EPD)
    ├── CMakeLists.txt
    ├── partitions.csv                         # Partition table (incl. 2MB EPDF fonts partition)
    ├── sdkconfig.defaults
    ├── nvs_secrets.csv.example                # 4-key NVS secrets template (no OAuth2)
    ├── main/                                  # ESP-IDF entrypoint (app_main.c, 04:30 JST wake & render)
    ├── components/                            # Modular C components:
    │   ├── epd_hal/                           # 1bpp framebuffer, SPI/GPIO pins, partial refresh hook
    │   ├── font_renderer/                     # 2-size local JP bitmap font blit interface (EPDF v1)
    │   ├── input_driver/                      # GPIO buttons (BOOT/UP/DOWN/PUSH) unified action mapping
    │   ├── kinsoku_layout/                    # Pure-C UTF-8 + Japanese Kinsoku + layout cache
    │   ├── power_pmic/                        # AXP2101 (0x34) battery %, charging & sleep preparation
    │   ├── storage/                           # SD/LittleFS + cJSON loader/saver (`category` support)
    │   ├── ui_state/                          # List (category badges) -> Reader -> Star + header status
    │   └── wifi_sync/                         # Nightly Wi-Fi wake + Bearer token HTTPS Sync API client
    └── tests/                                 # Host-runnable C unit tests (`gcc -std=c11 -Wall -Wextra -Werror`)
```

---

## Architecture Overview & Nightly Timeline (JST)

```text
  [Google News RSS Search (JP + EN)]
     physics | maker | yokohama | ai_google | watch (active starred topics)
          │
          ▼  04:00 JST (Cloud Scheduler -> Cloud Run Job: esp-reader-nightly)
  ┌───────────────────────────────┐        ┌──────────────────────────────────────────┐
  │  Cloud Run Job (batch/)       │◄──────►│  Private GCS Bucket                      │
  │  1. Read device_state.json    │  GCS   │  gs://espresso-server-esp-reader         │
  │  2. Update topics_watch.json  │  gen   │  - digest_latest.json  (Cloud -> Device) │
  │  3. Fetch RSS + Gemini JP sum │  match │  - device_state.json   (Device -> Cloud) │
  │  4. Write digest_latest.json  │        │  - topics_watch.json   (Cloud loop)      │
  └───────────────────────────────┘        └────────────────────┬─────────────────────┘
                                                                │ IAM (Service Account)
                                                                ▼
                                           ┌──────────────────────────────────────────┐
                                           │  Cloud Run Service (sync_api/)           │
                                           │  esp-reader-sync (scale-to-zero)         │
                                           │  - Authorization: Bearer <DEVICE_TOKEN>  │
                                           │  - GET /healthz                          │
                                           │  - GET /v1/digest?since_revision=<rev>   │
                                           │  - PUT /v1/state                         │
                                           └────────────────────┬─────────────────────┘
                                                                │ 04:30 JST (HTTPS + Bearer)
                                                                ▼
                                           ┌──────────────────────────────────────────┐
                                           │  ESP32-S3 + 3.97" 1bpp EPD HAT           │
                                           │  - Wake -> SNTP -> PUT state -> GET dig  │
                                           │  - Render fresh List view onto e-paper   │
                                           │  - Sleep EPD/SD/Wi-Fi -> Deep Sleep      │
                                           └──────────────────────────────────────────┘
```

### Daily Timeline (JST)

1. **04:00 JST — Cloud Batch (`esp-reader-nightly`)**:
   - Reads `device_state.json` and `topics_watch.json` from GCS.
   - Reconciles `starred_ids`: promotes new tags (bounded by `max_new_per_run` and `max_active_topics`), decays stale topics, and immediately removes any topic whose backing stars were cleared.
   - Fetches Google News RSS Search feeds (JP + EN) across the 4 core categories plus active `watch` topics, deduplicates and balances (24–30 rich articles/day for a ~1-hour commute), and translates/summarizes every article into 10–18 detailed Japanese paragraphs via Gemini.
   - Writes `topics_watch.json` and `digest_latest.json` atomically to GCS using `if_generation_match`.
2. **04:30 JST — Device Wake & Pre-Render (`ESP_SLEEP_WAKEUP_TIMER`)**:
   - ESP32-S3 wakes from deep sleep, connects to Wi-Fi STA, and syncs wall-clock time via SNTP (`pool.ntp.org`, `TZ=JST-9`).
   - If local state is dirty, sends `PUT /v1/state` with `Authorization: Bearer <api_token>`.
   - Requests `GET /v1/digest?since_revision=<current_rev>` (`304 Not Modified` if already up to date; `200 OK` streams to a `.tmp` file and atomically replaces `digest_latest.json`).
   - Renders the updated List screen onto the 1bpp e-paper, powers down the EPD and SD card, isolates RTC GPIOs, and returns to deep sleep so the fresh morning digest is already displayed when the user wakes up.

---

## Categories & Star-to-Topic Watch Loop

| `category` | List Badge | Scope |
| :--- | :--- | :--- |
| `physics` | `[物理]` | Theoretical, quantum, and particle physics / theory of everything (EN + JP sources) |
| `maker` | `[工作]` | ZMK keyboards, ESP32, and DIY hardware community (EN + JP sources) |
| `yokohama` | `[横浜]` | Yokohama sightseeing, culture, and local events (JP sources) |
| `ai_google` | `[AI]` | Google Gemini and Antigravity news (EN + JP sources) |
| `watch` | `[追跡]` | Dynamic Google News RSS queries generated from `active` topics in `topics_watch.json` |

### Immediate Unstar Handling (No Sticky Topic Boosting)

- `device_state.starred_ids` is the **authoritative set of currently starred articles**.
- On each batch run, for every tracked topic in `topics_watch.topics`:
  1. Filter `source_article_ids` to IDs still present in `device_state.starred_ids`.
  2. If `source_article_ids` becomes empty (all backing stars were removed), the batch job **immediately** sets `status = "removed"`, `weight = 0.0`, `source_article_ids = []`, and `removed_at = <now>`.
  3. Removed topics receive zero boost and generate no `watch` queries on that very run.
- Bounded expansion prevents runaway topic drift:
  - New promotions per run are capped by `max_new_per_run` (default `3`).
  - Total `"active"` topics are capped by `max_active_topics` (default `12`); excess lowest-weight / stalest topics transition to `"decayed"`.

---

## Hardware Controls & Header Bar Status

Button mapping is unified between the List and Reader screens so `BOOT` always toggles ★ Star:

| Button | Press | List Screen | Reader Screen |
| :--- | :--- | :--- | :--- |
| `BOOT` | Short | ★ Star toggle | ★ Star toggle (unified with List) |
| `PUSH` | Short | Open article | Back to List |
| `UP` / `DOWN` | Short | Previous / next article | Previous / next page |
| `UP` / `DOWN` | Long (1s) | Toggle orientation / font size | Toggle orientation / font size |
| `BOOT` | Long (2s) | Manual Wi-Fi sync | Manual Wi-Fi sync |

### Header Bar Power & Sleep Indicator (AXP2101)
- The top-right corner of the header bar on both List and Reader screens displays the live battery state from the **AXP2101 PMIC (`0x34`)** along with the device power/sleep mode:
  - Examples: `85%`, `CHG 85%`, `85% SYNC`, `85% SLP`, `CHG 85% SLP`, or `--% SLP` when the PMIC is unavailable.
  - Right before deep sleep, the header updates to **`SLP`** via partial refresh so it is immediately clear whether the device is awake or sleeping.
  - During timer/cold-boot/manual Wi-Fi sync, **`SYNC`** is displayed in the header bar; waking via `BOOT` clears `SLP` back to active mode.

---

## JSON Data Contract Summary

All three contracts use JSON Schema Draft 2020-12, `snake_case` keys, `schema_version: 1`, `additionalProperties: false`, and flat C-friendly types for `cJSON` parsing. The v3 deep-reading upgrade keeps `schema_version: 1` (backward compatible).

| File | Direction | Key Fields |
| :--- | :--- | :--- |
| [`digest_latest.schema.json`](schemas/digest_latest.schema.json) | Cloud -> Device | `schema_version`, `edition`, `generated_at`, `revision`, `articles[]` (`id`, `channel`, `category`, `source`, `title`, `lead`, `paragraphs[]`, `url`, `tags[]`, `edition`) |
| [`device_state.schema.json`](schemas/device_state.schema.json) | Device -> Cloud | `schema_version`, `edition`, `device_revision`, `base_revision`, `updated_at`, `starred_ids[]`, `read_ids[]`, `pref_orient` (`"portrait"` \| `"landscape"`), `pref_font_scale` (`1` \| `2`) |
| [`topics_watch.schema.json`](schemas/topics_watch.schema.json) | Cloud loop | `schema_version`, `revision`, `updated_at`, `last_device_revision`, `max_active_topics`, `max_new_per_run`, `topics[]` (`topic`, `label`, `status`, `weight`, `source_article_ids[]`, `promoted_at`, `last_boosted_at`, `removed_at`) |

### `digest_latest.schema.json` Volume & Bounds
- Target reading volume: **24–30 articles/day**, each with **10–18 detailed Japanese paragraphs** (~200–500 JP chars per paragraph, 10+ portrait pages on the 3.97" EPD for a ~1-hour commute).
- Hard schema bounds (unchanged from v2 to keep ESP32-S3 memory bounded):
  - `articles`: `minItems: 0`, `maxItems: 50`
  - `title`: `maxLength: 200`
  - `lead`: `maxLength: 500`
  - `paragraphs`: `minItems: 1`, `maxItems: 30`
  - `paragraphs[]`: `maxLength: 2000`

### `pref_font_scale` Convention
- `1`: Standard / compact local Japanese bitmap font.
- `2`: Large local Japanese bitmap font.
- Changing `pref_orient` or `pref_font_scale` invalidates the on-device layout cache and re-paginates from the local `digest_latest.json` without network access.

---

## Sync API & Optimistic Concurrency

### Cloud Run Sync API (`sync_api/`)
- **Auth**: Every `/v1/*` endpoint requires `Authorization: Bearer <token>`, verified with constant-time `hmac.compare_digest` against `DEVICE_API_TOKEN` (injected from Secret Manager). Unauthenticated or invalid requests return `401 Unauthorized`.
- **`GET /healthz`**: Unauthenticated liveness check returning `200 {"status": "ok"}`.
- **`GET /v1/digest`**:
  - Supports `?since_revision=<int>` and `If-None-Match: W/"rev-<rev>"`.
  - Returns `304 Not Modified` with `ETag: W/"rev-<rev>"` when the device already has the latest revision.
  - Otherwise returns `200 OK` with raw `digest_latest.json`, `ETag: W/"rev-<rev>"`, and `Cache-Control: no-store` (`404` if not yet generated).
- **`PUT /v1/state`**:
  - Validates the payload against the `device_state.schema.json` contract (`400`/`422` on invalid input).
  - Checks existing `device_state.json` in GCS: if existing `device_revision > incoming.device_revision`, returns `409 Conflict` with the current revision; otherwise writes atomically with `if_generation_match` and returns `200 {"status": "ok", "device_revision": ...}`.

### GCS Concurrency (`batch/`)
- The nightly batch job reads `topics_watch.json` and `digest_latest.json` along with their GCS object generation numbers.
- If `device_state.device_revision <= topics_watch.last_device_revision`, star-delta processing is idempotent.
- Writes increment `revision` and pass `if_generation_match` (including `0` on first-run creation) so concurrent job executions cannot clobber each other.

---

## Device Secrets (4-Key NVS — No OAuth2)

Firmware credentials live in the ESP32-S3 NVS `"secrets"` namespace (`firmware/nvs_secrets.csv.example`; never commit real credentials):

| Key | Description |
| :--- | :--- |
| `wifi_ssid` | Wi-Fi SSID |
| `wifi_pass` | Wi-Fi password |
| `api_base_url` | Cloud Run Sync API URL (e.g. `https://esp-reader-sync-xxxxx.a.run.app`) |
| `api_token` | Static Bearer token matching Secret Manager `esp-reader-device-token` |

---

## Verification Plan

All four subtrees are verifiable on a Linux host without live cloud credentials or ESP32 hardware:

1. **JSON Schemas & Examples**:
   ```bash
   python3 schemas/validate_schemas.py
   ```
2. **Batch Pipeline Python Unit Tests** (GCS/local store, Google News RSS, category balancing, Star watch loop, schema conformance):
   ```bash
   python3 -m unittest discover -s batch/tests -v
   ```
3. **Sync API Python Unit Tests** (`/healthz`, Bearer auth, `GET /v1/digest` 200/304, `PUT /v1/state` 200/409/422):
   ```bash
   python3 -m unittest discover -s sync_api/tests -v
   ```
4. **Firmware Host C Unit Tests** (Kinsoku, layout cache, `category` parsing & UI badges, 4-key Bearer sync client):
   ```bash
   make -C firmware/tests clean test
   ```
