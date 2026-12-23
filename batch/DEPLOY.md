# Deploying the `batch/` Cloud Run Job

This service is a **stateless** nightly Google Cloud Run Job that reads `device_state.json` and `topics_watch.json` from a dedicated Google Drive folder, fetches RSS/Atom feeds, formats articles into structured JSON via the Gemini API (`google-genai`), updates topic weights from user stars, and writes `digest_latest.json` and `topics_watch.json` back to Google Drive.

No stateful database (Cloud SQL, Firestore, Redis) is used.

---

## 1. Prerequisites & Explicit TODOs

Before deploying to production, resolve these configuration TODOs (never commit secrets to git):

- [ ] **TODO (`PROJECT_ID`, `REGION`)**: Set your GCP project ID and canonical region (e.g., `asia-northeast1` for Japan or `us-east1`).
- [ ] **TODO (`GEMINI_API_KEY`)**: Provision a Gemini API key and store it in Secret Manager (secret name: `epaper-gemini-api-key`).
- [ ] **TODO (`DRIVE_FOLDER_ID`)**: Create a dedicated Google Drive folder (e.g., `epaper-news-reader/`) and record its folder ID.
- [ ] **TODO (Drive Auth & Scope)**: Choose one of the two Google Drive auth models and wire credentials:
  1. **Service Account (recommended for personal folder shared with the SA)**: Share the dedicated Drive folder with `epaper-batch-sa@${PROJECT_ID}.iam.gserviceaccount.com` (Editor role on that folder only) and use Application Default Credentials (ADC) with scope `https://www.googleapis.com/auth/drive.file` (or `https://www.googleapis.com/auth/drive` if reading files uploaded by the ESP32 device's user OAuth token).
  2. **User OAuth2 Refresh Token**: Store a restricted OAuth2 client/refresh token JSON in Secret Manager (secret name: `epaper-drive-oauth-json`) if both the ESP32 device and batch job operate in the same user's `drive.file` app-created folder.
- [ ] **TODO (`NEWS_FEEDS_JSON`)**: Override the default RSS/Atom feed list via env var or Secret Manager if desired.

---

## 2. IAM Least-Privilege Design

Create two separate, narrowly scoped service accounts:

1. **Job Runtime SA (`epaper-batch-sa`)**:
   - Granted `roles/secretmanager.secretAccessor` **only** on `epaper-gemini-api-key` (and `epaper-drive-oauth-json` if using user OAuth).
   - Granted **no** project-wide editor/owner or database roles.
   - Granted Editor access **only** to the single dedicated Google Drive folder (if using SA Drive auth).
2. **Scheduler Invoker SA (`epaper-scheduler-sa`)**:
   - Granted `roles/run.invoker` **only** on the `epaper-digest-batch` Cloud Run Job.

---

## 3. Setup Commands (`gcloud`)

Set shell variables first:

```bash
export PROJECT_ID="YOUR_PROJECT_ID"          # TODO: set real GCP project ID
export REGION="asia-northeast1"              # TODO: set preferred region
export DRIVE_FOLDER_ID="YOUR_DRIVE_FOLDER_ID" # TODO: set Drive folder ID
export JOB_NAME="epaper-digest-batch"
export BATCH_SA="epaper-batch-sa@${PROJECT_ID}.iam.gserviceaccount.com"
export SCHEDULER_SA="epaper-scheduler-sa@${PROJECT_ID}.iam.gserviceaccount.com"
```

### 3.1 Create Service Accounts

```bash
gcloud iam service-accounts create epaper-batch-sa \
  --project="${PROJECT_ID}" \
  --display-name="e-paper reader batch job runtime SA" \
  --quiet

gcloud iam service-accounts create epaper-scheduler-sa \
  --project="${PROJECT_ID}" \
  --display-name="e-paper reader Cloud Scheduler invoker SA" \
  --quiet
```

### 3.2 Store Secrets in Secret Manager

```bash
# TODO: Replace placeholder with real Gemini API key via stdin (never commit to git)
gcloud secrets create epaper-gemini-api-key \
  --project="${PROJECT_ID}" \
  --replication-policy=automatic \
  --quiet

printf '%s' "REPLACE_WITH_GEMINI_API_KEY" | gcloud secrets versions add epaper-gemini-api-key \
  --project="${PROJECT_ID}" \
  --data-file=- \
  --quiet

# Least-privilege secret access for the batch job SA only
gcloud secrets add-iam-policy-binding epaper-gemini-api-key \
  --project="${PROJECT_ID}" \
  --member="serviceAccount:${BATCH_SA}" \
  --role="roles/secretmanager.secretAccessor" \
  --quiet
```

### 3.3 Deploy the Cloud Run Job

Run from `/home/antigravity/epaper-news-reader/batch`:

```bash
CLOUDSDK_CORE_INTERACTIVE_UX_STYLE=OFF gcloud run jobs deploy "${JOB_NAME}" \
  --project="${PROJECT_ID}" \
  --region="${REGION}" \
  --source=. \
  --service-account="${BATCH_SA}" \
  --tasks=1 \
  --max-retries=1 \
  --task-timeout=300s \
  --memory=512Mi \
  --cpu=1 \
  --set-env-vars="DRIVE_FOLDER_ID=${DRIVE_FOLDER_ID},GEMINI_MODEL=gemini-4-hydrogen,DIGEST_MAX_ARTICLES=12" \
  --set-secrets="GEMINI_API_KEY=epaper-gemini-api-key:latest" \
  --quiet
```

### 3.4 Run Once Manually to Verify

```bash
gcloud run jobs execute "${JOB_NAME}" \
  --project="${PROJECT_ID}" \
  --region="${REGION}" \
  --wait \
  --quiet
```

### 3.5 Schedule Nightly Execution with Cloud Scheduler

Grant the scheduler SA `roles/run.invoker` on this job only, then create a nightly 04:30 JST trigger:

```bash
gcloud run jobs add-iam-policy-binding "${JOB_NAME}" \
  --project="${PROJECT_ID}" \
  --region="${REGION}" \
  --member="serviceAccount:${SCHEDULER_SA}" \
  --role="roles/run.invoker" \
  --quiet

gcloud scheduler jobs create http "${JOB_NAME}-nightly" \
  --project="${PROJECT_ID}" \
  --location="${REGION}" \
  --schedule="30 4 * * *" \
  --time-zone="Asia/Tokyo" \
  --uri="https://${REGION}-run.googleapis.com/apis/run.googleapis.com/v1/namespaces/${PROJECT_ID}/jobs/${JOB_NAME}:run" \
  --http-method=POST \
  --oauth-service-account-email="${SCHEDULER_SA}" \
  --max-retry-attempts=2 \
  --quiet
```

---

## 4. Offline Local Dry-Run & Tests

No live API keys or GCP credentials are required for local testing:

```bash
cd /home/antigravity/epaper-news-reader/batch
python3 -m src.main --dry-run --fixture-dir ./tests/fixtures --output-dir /tmp/epaper-dry-run
python3 -m unittest discover -s tests -v
```
