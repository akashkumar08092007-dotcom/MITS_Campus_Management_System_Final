# MITS Campus Management & Smart Parking System

A browser-based campus operations prototype for MITS Gwalior. This package contains the C++/Crow backend, SQLite database setup, administrator dashboard, eight gate/camera stations, a Tesseract OCR vehicle-entry workflow, and a separate Android SMS-gateway source patch.

> **Project status:** this is a development/demo build, not an institution-approved production deployment. It must pass the target Mac build, authenticated API smoke tests and physical-device workflow tests before being described as fully operational.

## What is included

- **Identity records:** student, staff and visitor records in one database, with opaque QR credentials issued for records created in this application.
- **Pedestrian movement:** walking-person entry and exit, with duplicate active sessions rejected.
- **Vehicle movement:** separate car and two-wheeler flows. The identity station creates a five-minute temporary ticket; the plate station reads the number plate using server-side Tesseract OCR; a valid, confirmed OCR result is required before a slot is allocated.
- **Parking:** 55 configured spaces — A1–A10 for cars and B1–J5 for two-wheelers. Slot allocation and session updates are performed on the server inside SQLite transactions.
- **Dashboard:** live campus and parking snapshot, branch-wise student presence, parking map and camera-station links. Dashboard counts represent recorded scans, not a guarantee that every person on campus has scanned.
- **Access control:** login sessions and SUPER_ADMIN, ADMIN, GATE_OPERATOR and VIEWER roles. SUPER_ADMIN can create gate accounts.
- **SMS queue:** one entry notification can be queued after successful vehicle allocation. Automatic dispatch is **disabled by default** and uses a separate Android gateway token.
- **Android gateway patch:** Compose-based tablet app source for polling the authenticated SMS queue, using Android's default SMS SIM and reporting the Android send callback.

## Architecture

```text
Camera phones / admin browser / tablet
                |
        HTTPS or trusted LAN
                |
        C++17 + Crow API
                |
        SQLite (WAL mode)
          /           \
  People & visits   Parking sessions / slots
          \           /
        Admin dashboard + SMS outbox
                         |
                  Android SMS Gateway
```

## Build and run on macOS (Apple Silicon)

1. Install dependencies:

   ```bash
   xcode-select --install
   brew install cmake sqlite openssl tesseract
   ```

   CMake downloads the pinned standalone Asio and Crow sources on the first configure/build, so an internet connection is required for the first build.

2. In Terminal, open the project directory and create the local configuration:

   ```bash
   cd "$HOME/Downloads/MITS_Campus_Management_System 2"
   cp .env.example .env
   openssl rand -hex 32
   ```

3. Edit `.env`. Paste the generated random value after `MITS_SMS_GATEWAY_TOKEN=`. Leave `MITS_SMS_AUTOSEND_ENABLED=0` for initial testing. Keep the admin password blank on a fresh database to have the server generate a strong one-time password in the terminal.

4. Start the server:

   ```bash
   ./scripts/start.sh
   ```

   On first launch, note the printed Super Admin username and generated password. Save them securely; the random password is not printed again after the account exists.

5. Open `http://localhost:18080` on the Mac. Sign in as the Super Admin. Create a separate `GATE_OPERATOR` account under **Gate accounts**. Sign in on every camera device using that Gate Operator account on the same site origin.

The database is stored at `data/mits.db`. Do not delete it to “reset” the server unless you intentionally want to remove all people, visitor, vehicle and session records.

## Gate station workflow

There are eight pages under `/cameras/`:

| Station | URL | Purpose |
|---|---|---|
| Car identity entry | `/cameras/car-entry.html` | Validate a student/visitor QR and issue a short-lived plate ticket |
| Bike identity entry | `/cameras/bike-entry.html` | Same workflow for two-wheelers |
| Walking entry | `/cameras/walk-entry.html` | Record a pedestrian entry without creating a parking session |
| Car plate | `/cameras/car-plate.html` | Read the temporary ticket and capture the car plate for OCR |
| Bike plate | `/cameras/bike-plate.html` | Read the temporary ticket and capture the two-wheeler plate |
| Car exit | `/cameras/car-exit.html` | Close the active car session and release its slot |
| Bike exit | `/cameras/bike-exit.html` | Close the active two-wheeler session and release its slot |
| Walking exit | `/cameras/walk-exit.html` | Close the active pedestrian session |

**Vehicle entry sequence:** scan the person's identity QR at the car/bike identity station → show the temporary five-minute ticket → scan that ticket at the matching plate station → frame the number plate → run OCR (maximum three attempts) → confirm the OCR output shown by the system → server allocates the slot and records the session. The plate is not a free-text field and there is no manual plate override in this workflow.

**Camera security context:** browser camera APIs require HTTPS or localhost. The Mac's `localhost` address on an Android device refers to the Android device, not the Mac. Do not use the Mac LAN IP over plain HTTP and expect camera access. For remote demo access, use a secure HTTPS reverse proxy/tunnel and protect the public application with an access layer. Do not expose a development server with real student records on an unrestricted public URL.

**QR identity limitation:** the application validates opaque tokens already stored in its own `qr_credentials` table. QR tokens issued when creating records in this dashboard work with this project. Official MITS ID cards that point to the institution's external verification service require an authorized import/integration of their opaque tokens; this package does not bypass or scrape the institutional verification system.

**OCR limitation:** Tesseract is an OCR engine, not a complete automatic number-plate recognition model. It reads the captured crop and validates the recognized text against supported Indian registration formats. Camera angle, blur, glare, plate font, lighting and dirt can reduce accuracy. Test it using representative real plates; keep the gate operator in the loop. An OCR result accepted by the regex is not proof that the physical vehicle is authorized.

## Android SMS gateway setup

The separate Android Studio project already uses package `com.mits.smsgateway`. This package includes replacement files under `android-sms-gateway-patch/` (after packaging) for:

- `MainActivity.kt`
- `AndroidManifest.xml`

Copy those files into the matching locations in your existing `MITSSMSGateway` Android Studio project, sync/build, install on the POCO Pad, and grant the SMS permission. The gateway uses the Android default SMS SIM; your tablet previously reported Jio as the default SMS subscription.

On the Mac, generate a strong gateway token (`openssl rand -hex 32`) and set the same value in `.env` as `MITS_SMS_GATEWAY_TOKEN`. Keep `MITS_SMS_AUTOSEND_ENABLED=0` until the queue is reviewed. Restart the backend after editing `.env`.

On the tablet, enter the current Mac LAN URL (for example `http://<mac-LAN-IP>:18080`) when both devices are on the same trusted Wi-Fi, or the protected HTTPS demo URL when using a remote connection. Paste the gateway token directly into the tablet app; never send it in chat or include it in screenshots. Tap **Test Backend & Token** first.

### SMS safety — read before enabling

Old development queues may contain test destinations or outdated messages. **Do not start the gateway until pending rows have been inspected.** On the Mac, from the project directory:

```bash
sqlite3 data/mits.db "SELECT id,destination,status,retry_count,body FROM sms_outbox WHERE status IN ('QUEUED','RETRY','PENDING','SENDING') ORDER BY id;"
```

If the migration archived an older queue schema, inspect the corresponding `sms_outbox_legacy_archive*` table too. Resolve or remove test rows only after making a database backup. Then, and only if you intend to send queued SMS, set `MITS_SMS_AUTOSEND_ENABLED=1` in `.env` and restart the backend. The tablet app will refuse to start automatic sending while the server reports auto-send disabled.

The Android `SENT` callback indicates that Android's telephony service accepted the send request; it is not a delivery receipt. Carrier charges may apply. Keep the gateway app open while polling; it is not implemented as a persistent background service.

## Backup and smoke tests

Create a SQLite backup:

```bash
./scripts/backup.sh
```

Run static checks for all eight camera pages, dashboard wiring, Android manifest and SMS-safe default:

```bash
python3 tests/static_check.py
```

Run safe read-only API smoke tests (no records are created and no SMS is sent):

```bash
python3 tests/smoke_test.py
```

To also test authenticated dashboard/slot/logout paths, provide an existing account in the environment:

```bash
MITS_TEST_USERNAME=admin MITS_TEST_PASSWORD='your-password' python3 tests/smoke_test.py
```

## Verification still required before a real campus deployment

- Build this exact source with Crow/Asio on the target Mac and resolve any environment-specific compiler issues.
- Run the read-only smoke test against a fresh test database and a migrated copy of the existing database.
- Test all eight station pages on the actual Android phones/tablet over HTTPS, including QR decoding, camera release and permission denial.
- Test OCR against representative vehicle plates and validate the three-attempt policy under real gate conditions.
- Test end-to-end pedestrian and vehicle entry/exit, slot release, simultaneous gate requests and restart persistence.
- Check the SMS outbox before enabling dispatch; test with a controlled allow-listed test number and verify Android send results.
- Review authorization, rate limiting, HTTPS/access protection, backups, retention and emergency-headcount procedures with the institution.

No real institution student database or official MITS verification API is included. Do not upload real student records, credentials, gateway tokens, private TLS keys or database files to a public repository.
