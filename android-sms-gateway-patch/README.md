# Android SMS Gateway — replacement source files

This is a source patch for the existing Android Studio project `MITSSMSGateway` (package `com.mits.smsgateway`). It is not a standalone Android Studio project. It intentionally includes only the two files to replace; keep the existing Gradle files, theme, launcher resources and other project configuration.

## Install in Android Studio

1. Close the running app on the POCO Pad and open the existing `MITSSMSGateway` project.
2. Back up these current files first:
   - `app/src/main/java/com/mits/smsgateway/MainActivity.kt`
   - `app/src/main/AndroidManifest.xml`
3. Replace them with the matching files in this patch.
4. Sync Gradle and build/install the app. The existing project already uses Jetpack Compose, Material 3 and AndroidX Core, which this screen uses.
5. Open the app and grant the `SEND_SMS` permission when prompted.

## Connect to the Mac backend

- On the Mac and tablet on the same trusted Wi-Fi, enter the Mac's current LAN address, e.g. `http://<MAC-LAN-IP>:18080`.
- For a remote demo, enter the protected HTTPS tunnel URL. If a temporary tunnel URL changes after restart, update it in the app.
- Enter the same `MITS_SMS_GATEWAY_TOKEN` value configured in the Mac `.env` file. Enter it only on the tablet; do not paste it into chat, source code or screenshots.
- Tap **Test Backend & Token**. The app must report the gateway as authorized. It will also show whether automatic sending is enabled by the backend.

The app polls one message at a time and uses the Android **default SMS SIM**. Set Jio as the default SMS SIM in Android settings if it is not already selected. Keep the app screen open while running; this version is not a persistent background service. Battery optimization or screen sleep may interrupt polling.

## Safety

The server defaults to `MITS_SMS_AUTOSEND_ENABLED=0`; this app will not start the automatic gateway while the server reports that setting as disabled. Review the SMS outbox on the Mac before enabling it. Use a controlled test record/number first. Standard carrier charges may apply.

An Android `SENT` callback means the telephony service accepted the send request; it is not proof of delivery to the recipient. If a callback times out, the server marks the claim for manual review rather than automatically resending it, because actual delivery may be uncertain.
