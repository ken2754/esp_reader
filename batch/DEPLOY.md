# Deploying the `batch/` Cloud Run Job (Design Doc v2)

This service is a **stateless** nightly Google Cloud Run Job that reads `device_state.json`, `topics_watch.json`, and prior `digest_latest.json` from a private **Google Cloud Storage (GCS)** bucket, fetches cross-media news via **Google News RSS search** across 4 core categories (`physics`, `maker`, `yokohama`, `ai_google`) plus dynamic `watch` queries from user stars, translates and formats **all** articles (English & Japanese sources) into clear Japanese via the Gemini API (`google-genai`), and writes `digest_latest.json` and `topics_watch.json` back to GCS with `if_generation_match` optimistic concurrency.

No Google Drive, no OAuth2, and no stateful database (Cloud SQL, Firestore, Redis) are used.

---

## 1. Environment Variables & Secrets

| Variable | Source | Description |
| --- | --- | --- |
| `GCS_BUCKET_NAME` | Env var | Private GCS bucket name (e.g., `espresso-server-esp-reader`). |
| `GEMINI_API_KEY` | Secret Manager | Gemini API key (`gemini-api-key:latest`). |
| `GEMINI_MODEL` | Env var (optional) | Gemini model ID (default: `gemini-4-hydrogen`). |
| `DIGEST_MAX_ARTICLES` | Env var (optional) | Target articles per daily digest (default: `28`). |
| `DIGEST_SUMMARY_WORKERS` | Env var (optional) | Bounded worker threads for excerpt fetch & Gemini calls (default: `4`). |
| `GOOGLE_NEWS_QUERIES_JSON` | Env var (optional) | Optional JSON array overriding default Google News RSS queries. |

---

## 2. IAM Least-Privilege Design

1. **Job Runtime SA (`esp-reader-batch`)**:
   - `roles/storage.objectAdmin` **only** on the single private bucket `gs://${GCS_BUCKET_NAME}`.
   - `roles/secretmanager.secretAccessor` **only** on `gemini-api-key`.
   - No project-wide Editor/Owner or database roles.
2. **Scheduler Invoker SA (`esp-reader-scheduler`)**:
   - `roles/run.invoker` **only** on the `esp-reader-nightly` Cloud Run Job.

---

## 3. Setup & Deploy Commands (`gcloud`)

```bash
export PROJECT_ID="espresso-server"
export REGION="asia-northeast1"
export GCS_BUCKET_NAME="espresso-server-esp-reader"
export JOB_NAME="esp-reader-nightly"
export BATCH_SA="esp-reader-batch@${PROJECT_ID}.iam.gserviceaccount.com"
```

### 3.1 Create Private GCS Bucket & Grant Access

```bash
gcloud storage buckets create "gs://${GCS_BUCKET_NAME}" \
  --project="${PROJECT_ID}" \
  --location="${REGION}" \
  --uniform-bucket-level-access \
  --public-access-prevention \
  --quiet

gcloud storage buckets add-iam-policy-binding "gs://${GCS_BUCKET_NAME}" \
  --member="serviceAccount:${BATCH_SA}" \
  --role="roles/storage.objectAdmin" \
  --quiet
```

### 3.2 Deploy the Cloud Run Job

Run from `/home/antigravity/epaper-news-reader/batch`:

```bash
gcloud run jobs deploy "${JOB_NAME}" \
  --project="${PROJECT_ID}" \
  --region="${REGION}" \
  --source=. \
  --service-account="${BATCH_SA}" \
  --tasks=1 \
  --max-retries=1 \
  --task-timeout=900s \
  --memory=512Mi \
  --cpu=1 \
  --set-env-vars="GCS_BUCKET_NAME=${GCS_BUCKET_NAME},GEMINI_MODEL=gemini-4-hydrogen,DIGEST_MAX_ARTICLES=28,DIGEST_SUMMARY_WORKERS=4" \
  --set-secrets="GEMINI_API_KEY=gemini-api-key:latest" \
  --quiet
```

### 3.3 Execute Manually to Verify

```bash
gcloud run jobs execute "${JOB_NAME}" \
  --project="${PROJECT_ID}" \
  --region="${REGION}" \
  --wait \
  --quiet
```

### 3.4 Nightly Schedule (04:00 JST)

The batch job runs at **04:00 JST** so `digest_latest.json` is ready before the ESP32-S3 wakes at **04:30 JST** to sync via `esp-reader-sync`:

```bash
gcloud scheduler jobs create http "${JOB_NAME}-schedule" \
  --project="${PROJECT_ID}" \
  --location="${REGION}" \
  --schedule="0 4 * * *" \
  --time-zone="Asia/Tokyo" \
  --uri="https://${REGION}-run.googleapis.com/apis/run.googleapis.com/v1/namespaces/${PROJECT_ID}/jobs/${JOB_NAME}:run" \
  --http-method=POST \
  --oauth-service-account-email="esp-reader-scheduler@${PROJECT_ID}.iam.gserviceaccount.com" \
  --max-retry-attempts=2 \
  --quiet
```

---

## 4. Offline Local Dry-Run & Unit Tests

No live API keys or GCP credentials are required for local testing:

```bash
cd /home/antigravity/epaper-news-reader/batch
python3 -m src.main --dry-run --fixture-dir ./tests/fixtures --output-dir /tmp/epaper-dry-run
python3 -m unittest discover -s tests -v
```
