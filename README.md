# E-Paper News Reader (ESP32-S3 + Cloud Run Jobs)

An offline-first, text-only e-paper news reader built for the **Waveshare ESP32-S3 + 3.97" EPD HAT**, paired with a stateless **Google Cloud Run Jobs** nightly batch pipeline synchronized via **Google Drive JSON files**.

## Core Design Constraints

- **1bpp only, no images, no 2bpp grayscale**: Speed and responsiveness take priority over visual richness.
- **Edge-side layout & Japanese Kinsoku (禁則処理)**: All UTF-8 decoding, line wrapping, Japanese Kinsoku (行頭禁則 / 行末禁則), and pagination run locally in pure C on the ESP32-S3. Users can switch **portrait/landscape** and **2 discrete bitmap font sizes (`pref_font_scale`: `1` | `2`)** instantaneously without re-fetching from the cloud.
- **Fast offline triage**: List -> Reader -> Star toggle with immediate local partial/region e-paper feedback.
- **Stateless cloud batch**: No managed database. Google Drive holds three auditable JSON files (`digest_latest.json`, `device_state.json`, `topics_watch.json`).
- **Bounded star-to-topic loop**: Starring an article promotes its tags with hard caps (`max_active_topics`, `max_new_per_run`); removing a star immediately stops boosting / removes the corresponding topic on the next batch run.
- **Extensible channels**: MVP delivers `"channel": "news"`, with schema support for `"dev_changelog"`, `"longform"`, and `"field_notes"`.

---

## Monorepo Layout

```text
epaper-news-reader/
├── .gitignore                                 # Ignores build/test binaries, __pycache__, .env
├── README.md                                  # Architecture, contract, verification plan, TODOs
├── schemas/                                   # JSON Schema (Draft 2020-12) contract & validator
│   ├── digest_latest.schema.json              # Cloud -> Device daily text-only digest
│   ├── device_state.schema.json               # Device -> Cloud stars, read state, display prefs
│   ├── topics_watch.schema.json               # Cloud topic watch loop (bounded expansion & decay)
│   ├── validate_schemas.py                    # Host-runnable validator + positive/negative tests
│   └── examples/
│       ├── digest_latest.example.json         # Realistic JP + EN news digest example
│       ├── device_state.example.json          # Realistic device state example
│       └── topics_watch.example.json          # Active, decayed, and unstarred/removed topics
├── firmware/                                  # ESP-IDF C firmware (ESP32-S3 + 3.97" 1bpp EPD)
│   ├── CMakeLists.txt
│   ├── partitions.csv                         # Partition table (incl. 2MB EPDF fonts partition)
│   ├── sdkconfig.defaults
│   ├── main/                                  # ESP-IDF entrypoint (app_main.c)
│   ├── components/                            # Modular C components:
│   │   ├── epd_hal/                           # 1bpp framebuffer, SPI/GPIO pins, partial refresh hook
│   │   ├── kinsoku_layout/                    # Pure-C UTF-8 + Japanese Kinsoku + layout cache
│   │   ├── font_renderer/                     # 2-size local JP bitmap font blit interface (EPDF v1)
│   │   ├── storage/                           # SD/LittleFS + JSON loader/saver for contract JSON
│   │   ├── ui_state/                          # List -> Reader -> Star toggle state machine
│   │   └── wifi_sync/                         # Nightly Wi-Fi wake + Drive JSON sync task
│   └── tests/                                 # Host-runnable C unit tests (`gcc -Wall -Wextra`)
└── batch/                                     # Google Cloud Run Jobs Python 3.12 batch pipeline
    ├── Dockerfile
    ├── requirements.txt
    ├── DEPLOY.md                              # Cloud Run Jobs + Scheduler + IAM least-privilege
    ├── src/
    │   ├── main.py                            # CLI entrypoint (`--dry-run` / local fixtures)
    │   ├── fetcher.py                         # Pluggable channel fetcher (News RSS/Atom MVP)
    │   ├── summarizer.py                      # Gemini API (`google-genai`) structured JSON blocks
    │   ├── topics.py                          # Star-to-topic promotion, decay, unstar removal
    │   └── drive_client.py                    # Google Drive JSON I/O + ETag/revision concurrency
    └── tests/                                 # Python unit tests (topics, concurrency, schemas)
```

---

## Architecture Overview

```text
  [RSS / Atom Feeds]
          │
          ▼
  ┌───────────────────────────────┐        ┌──────────────────────────────────────┐
  │  Cloud Run Job (Nightly)      │◄──────►│  Google Drive (Stateless JSON Store) │
  │  1. Read device_state.json    │        │  - digest_latest.json  (Cloud -> Dev)│
  │  2. Update topics_watch.json  │        │  - device_state.json   (Dev -> Cloud)│
  │  3. Fetch + Gemini summarize  │        │  - topics_watch.json   (Cloud loop)  │
  │  4. Write digest_latest.json  │        └──────────────────┬───────────────────┘
  └───────────────────────────────┘                           │ Nightly Wi-Fi sync
                                                              ▼
                                           ┌──────────────────────────────────────┐
                                           │  ESP32-S3 + 3.97" 1bpp EPD HAT       │
                                           │  - SD/LittleFS JSON store (cJSON)    │
                                           │  - Pure-C Kinsoku + layout cache     │
                                           │  - 2 local JP bitmap font scales     │
                                           │  - List -> Reader -> Star partial UI │
                                           └──────────────────────────────────────┘
```

---

## JSON Data Contract Summary

All three contracts use JSON Schema Draft 2020-12, `snake_case` keys, `schema_version: 1`, `additionalProperties: false`, and flat C-friendly types for `cJSON` parsing.

| File | Direction | Key Fields |
| :--- | :--- | :--- |
| [`digest_latest.schema.json`](schemas/digest_latest.schema.json) | Cloud -> Device | `schema_version`, `edition`, `generated_at`, `revision`, `articles[]` (`id`, `channel`, `source`, `title`, `lead`, `paragraphs[]`, `url`, `tags[]`, `edition`) |
| [`device_state.schema.json`](schemas/device_state.schema.json) | Device -> Cloud | `schema_version`, `edition`, `device_revision`, `base_revision`, `updated_at`, `starred_ids[]`, `read_ids[]`, `pref_orient` (`"portrait"` \| `"landscape"`), `pref_font_scale` (`1` \| `2`) |
| [`topics_watch.schema.json`](schemas/topics_watch.schema.json) | Cloud loop | `schema_version`, `revision`, `updated_at`, `last_device_revision`, `max_active_topics`, `max_new_per_run`, `topics[]` (`topic`, `label`, `status`, `weight`, `source_article_ids[]`, `promoted_at`, `last_boosted_at`, `removed_at`) |

### `pref_font_scale` Convention
- `1`: Standard / compact local Japanese bitmap font.
- `2`: Large local Japanese bitmap font.
- Changing `pref_orient` or `pref_font_scale` invalidates the on-device layout cache and re-paginates from the local `digest_latest.json` without network access.

---

## Conflict, Version & Unstar Handling

### Optimistic Concurrency (Drive ETag + Revision Numbers)
1. **Device -> Cloud (`device_state.json`)**:
   - Every local mutation (star toggle, mark read, orientation/font change) increments `device_revision` and persists locally.
   - During nightly Wi-Fi sync, the device records the remote file's `base_revision` (and Drive HTTP `ETag` / `version` when available).
   - Uploads use conditional writes (`If-Match` header against the last-seen Drive ETag). If a `412 Precondition Failed` occurs, the device fetches the remote `device_state.json`, merges `read_ids` by union, preserves the newer `device_revision` for `starred_ids` and display preferences, bumps `device_revision`, and retries once.
2. **Cloud Batch (`topics_watch.json` & `digest_latest.json`)**:
   - The batch job reads `topics_watch.json` along with its Drive ETag/revision.
   - If `device_state.device_revision <= topics_watch.last_device_revision`, star-delta processing is idempotent (no duplicate boosting).
   - Writes to `topics_watch.json` and `digest_latest.json` increment `revision` and pass `If-Match` (Drive ETag) to prevent concurrent job runs from clobbering each other; on `412`, the job aborts safely and lets the next scheduled run retry.

### Immediate Unstar Handling (No Sticky Topic Boosting)
- `device_state.starred_ids` is the **authoritative set of currently starred articles**.
- On each batch run, for every tracked topic in `topics_watch.topics`:
  1. Filter `source_article_ids` to IDs still present in `device_state.starred_ids`.
  2. If `source_article_ids` becomes empty (all backing stars were removed), the batch job **immediately** sets `status = "removed"`, `weight = 0.0`, `source_article_ids = []`, and `removed_at = <now>`.
  3. Removed topics receive zero boost in the fetcher and ranker on that very run.
- Bounded expansion prevents runaway topic drift:
  - New promotions per run are capped by `max_new_per_run` (default `3`).
  - Total `"active"` topics are capped by `max_active_topics` (default `12`); excess lowest-weight / stalest topics transition to `"decayed"`.

---

## Verification Plan

All three subtrees are verifiable on a Linux host without live cloud credentials or ESP32 hardware:

1. **JSON Schemas & Examples**:
   ```bash
   python3 schemas/validate_schemas.py
   ```
2. **Firmware Host C Unit Tests** (Kinsoku, layout cache invalidation, UI state machine, JSON parsing):
   ```bash
   make -C firmware/tests test
   ```
3. **Batch Pipeline Python Unit Tests** (star promotion/demotion, bounded expansion, conflict handling, schema conformance):
   ```bash
   python3 -m unittest discover -s batch/tests -v
   ```

---

## Explicit TODO Checklist (Pre-Deployment / Hardware Bring-Up)

- [ ] **Google Cloud & Gemini Secrets**: Configure `GEMINI_API_KEY` (or Vertex AI ADC) in Secret Manager and bind to the Cloud Run Job (`batch/DEPLOY.md`).
- [ ] **Google Drive OAuth2 / Service Account**: Provision a dedicated Drive folder, record `DRIVE_FOLDER_ID` and file IDs (`digest_latest.json`, `device_state.json`, `topics_watch.json`), and scope credentials strictly to `https://www.googleapis.com/auth/drive.file` (or folder-scoped service account).
- [ ] **Firmware Wi-Fi & OAuth2 Credentials**: Supply Wi-Fi SSID/password, SNTP server config, and device OAuth2 refresh token in ESP-IDF NVS / `sdkconfig` (never commit secrets).
- [ ] **EPD Driver & Pin Verification**: Verify Waveshare 3.97" EPD HAT SPI/GPIO pin mapping and panel init/LUT/partial-refresh command sequences on physical hardware (`firmware/components/epd_hal/`).
- [ ] **Local Japanese Bitmap Fonts**: Bundle 1bpp Japanese + ASCII bitmap font binaries for `pref_font_scale` `1` and `2` into the firmware flash/LittleFS partition (`firmware/components/font_renderer/`).
