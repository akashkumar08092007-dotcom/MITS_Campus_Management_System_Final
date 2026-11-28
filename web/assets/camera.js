(() => {
  const $ = (selector) => document.querySelector(selector);
  const config = document.body.dataset;
  const mode = config.mode;
  const action = config.action;
  const station = config.station;
  const status = $("#status");
  const video = $("#video");
  const qrInput = $("#qrToken");
  let stream = null;
  let detector = null;
  let detecting = false;
  let ocrToken = "";
  let ocrAttempts = 0;
  const maxOcrAttempts = 3;

  function setStatus(message, bad = false) {
    status.textContent = message;
    status.classList.toggle("error", bad);
  }

  function authToken() {
    const value = localStorage.getItem("mits_token") || "";
    if (!value) throw new Error("Sign in on this device with a Gate Operator account first.");
    return value;
  }

  async function api(path, body) {
    const response = await fetch(path, {
      method: "POST",
      headers: {
        "Content-Type": "application/json",
        "Authorization": `Bearer ${authToken()}`
      },
      body: JSON.stringify(body)
    });
    let result = {};
    try { result = await response.json(); } catch (_) { }
    if (!response.ok) throw new Error(result.error || `Request failed (${response.status})`);
    return result;
  }

  function extractIdentity(raw) {
    const value = String(raw || "").trim();
    if (!value) return "";
    try {
      const url = new URL(value);
      const segments = url.pathname.split("/").filter(Boolean);
      const verifyIndex = segments.indexOf("verify-id");
      if (verifyIndex >= 0 && segments[verifyIndex + 1]) return segments[verifyIndex + 1];
    } catch (_) { /* QR payload may be the opaque token directly */ }
    return value;
  }

  function showQr(target, value) {
    const host = $(target);
    host.innerHTML = "";
    if (typeof QRCode === "undefined") {
      host.textContent = `Temporary entry token: ${value}`;
      return;
    }
    new QRCode(host, { text: value, width: 190, height: 190, correctLevel: QRCode.CorrectLevel.M });
  }

  function stopCamera() {
    detecting = false;
    if (stream) stream.getTracks().forEach((track) => track.stop());
    stream = null;
    video.srcObject = null;
    $("#startCamera").disabled = false;
    $("#stopCamera").disabled = true;
  }

  async function scanFrame() {
    if (!detecting || !detector || !stream) return;
    try {
      const codes = await detector.detect(video);
      if (codes.length && codes[0].rawValue) {
        const raw = codes[0].rawValue;
        detecting = false;
        stopCamera();
        await handleScannedValue(raw);
        return;
      }
    } catch (error) {
      setStatus(`QR scan error: ${error.message}. You can enter the token manually.`, true);
      detecting = false;
      return;
    }
    window.setTimeout(scanFrame, 250);
  }

  async function startCamera() {
    try {
      if (!window.isSecureContext || !navigator.mediaDevices?.getUserMedia) {
        throw new Error("Camera requires HTTPS or localhost. Open the HTTPS demo URL or localhost on this device.");
      }
      stream = await navigator.mediaDevices.getUserMedia({
        audio: false,
        video: { facingMode: { ideal: "environment" }, width: { ideal: 1280 }, height: { ideal: 720 } }
      });
      video.srcObject = stream;
      await video.play();
      $("#startCamera").disabled = true;
      $("#stopCamera").disabled = false;
      if (action === "plate" && qrInput.value.trim()) {
        setStatus("Ticket loaded. Frame the registration plate clearly, then tap Capture & Read.");
        return;
      }
      if ("BarcodeDetector" in window) {
        detector = new BarcodeDetector({ formats: ["qr_code"] });
        detecting = true;
        setStatus("Camera ready. Hold the QR code steady inside the frame.");
        scanFrame();
      } else {
        setStatus("This browser has no built-in QR decoder. Paste the QR token below, then use the submit button if available.");
      }
    } catch (error) {
      stopCamera();
      setStatus(error.message || "Unable to open camera.", true);
    }
  }

  async function handleScannedValue(raw) {
    if (action === "prepare") {
      const qrToken = extractIdentity(raw);
      if (!qrToken) return setStatus("No identity token found in QR.", true);
      qrInput.value = qrToken;
      await prepareVehicleEntry();
      return;
    }
    if (action === "plate") {
      qrInput.value = String(raw).trim();
      setStatus("Temporary entry ticket scanned. Start the camera and read the plate.");
      return;
    }
    qrInput.value = extractIdentity(raw);
    await submitQrAction();
  }

  async function prepareVehicleEntry() {
    try {
      const token = extractIdentity(qrInput.value);
      if (!token) throw new Error("Scan or enter the MITS identity QR token.");
      setStatus("Verifying identity and creating a short-lived plate ticket…");
      const result = await api("/api/entry/prepare", { mode, qr_token: token });
      $("#personLabel").textContent = `${result.person_name} · ${result.person_type} · ${mode}`;
      $("#ticketText").textContent = result.entry_token;
      showQr("#handoffQr", result.entry_token);
      $("#handoffPanel").classList.remove("hidden");
      setStatus("Identity verified. The temporary ticket expires in 5 minutes. Scan the ticket at the matching plate station.");
      stopCamera();
    } catch (error) {
      setStatus(error.message, true);
    }
  }

  async function submitQrAction() {
    try {
      const token = extractIdentity(qrInput.value);
      if (!token) throw new Error("Scan or enter the QR token first.");
      const result = await api(`/api/scan/${action}/${mode}`, { qr_token: token });
      setStatus(result.status === "ENTRY_RECORDED" ? "Walking entry recorded." : "Exit recorded successfully.");
      $("#result").textContent = JSON.stringify(result, null, 2);
      stopCamera();
    } catch (error) {
      setStatus(error.message, true);
    }
  }

  function capturePlateFrame() {
    if (!stream || video.readyState < 2 || !video.videoWidth) throw new Error("Start the camera before capturing the plate.");
    const cropWidth = Math.round(video.videoWidth * 0.86);
    const cropHeight = Math.round(video.videoHeight * 0.36);
    const sx = Math.round((video.videoWidth - cropWidth) / 2);
    const sy = Math.round((video.videoHeight - cropHeight) / 2);
    const canvas = document.createElement("canvas");
    canvas.width = cropWidth;
    canvas.height = cropHeight;
    const context = canvas.getContext("2d", { willReadFrequently: true });
    context.drawImage(video, sx, sy, cropWidth, cropHeight, 0, 0, cropWidth, cropHeight);
    return canvas.toDataURL("image/jpeg", 0.94);
  }

  async function readPlate() {
    if (ocrAttempts >= maxOcrAttempts) {
      setStatus("Three OCR attempts have been used. Entry is blocked for this ticket. Scan the identity QR again to start a new ticket.", true);
      $("#capturePlate").disabled = true;
      return;
    }
    try {
      const entryToken = qrInput.value.trim();
      if (!entryToken) throw new Error("Scan the temporary entry ticket QR first.");
      const imageData = capturePlateFrame();
      ocrAttempts += 1;
      $("#ocrAttempts").textContent = `${ocrAttempts} / ${maxOcrAttempts}`;
      setStatus(`Reading the plate with Tesseract OCR (attempt ${ocrAttempts} of ${maxOcrAttempts})…`);
      const result = await api("/api/ocr/plate", { entry_token: entryToken, image_data: imageData });
      if (!result.valid || !result.ocr_token) throw new Error(result.error || "Plate not confidently recognized.");
      ocrToken = result.ocr_token;
      $("#recognizedPlate").textContent = result.plate;
      $("#confirmEntry").classList.remove("hidden");
      $("#capturePlate").disabled = false;
      setStatus(`OCR recognized ${result.plate}. Confirm the displayed plate to complete the entry.`);
    } catch (error) {
      ocrToken = "";
      $("#confirmEntry").classList.add("hidden");
      setStatus(`${error.message} ${ocrAttempts >= maxOcrAttempts ? "Entry is blocked after three OCR attempts." : "You may reframe and retry."}`, true);
      if (ocrAttempts >= maxOcrAttempts) $("#capturePlate").disabled = true;
    }
  }

  async function completeVehicleEntry() {
    try {
      if (!ocrToken) throw new Error("A valid OCR result is required.");
      setStatus("Completing parking allocation…");
      const result = await api("/api/entry/complete", {
        entry_token: qrInput.value.trim(),
        ocr_token: ocrToken
      });
      $("#result").textContent = JSON.stringify(result, null, 2);
      $("#confirmEntry").classList.add("hidden");
      stopCamera();
      setStatus(`Entry complete. Assigned slot: ${result.slot}. SMS has been queued if a valid mobile number is registered.`);
    } catch (error) {
      setStatus(error.message, true);
    }
  }

  $("#startCamera").addEventListener("click", startCamera);
  $("#stopCamera").addEventListener("click", stopCamera);
  if ($("#submitQr")) $("#submitQr").addEventListener("click", () => {
    if (action === "prepare") prepareVehicleEntry();
    else submitQrAction();
  });
  if ($("#capturePlate")) $("#capturePlate").addEventListener("click", readPlate);
  if ($("#confirmEntryAction")) $("#confirmEntryAction").addEventListener("click", completeVehicleEntry);
  window.addEventListener("pagehide", stopCamera);

  if (action === "plate") {
    setStatus("Sign in on this device, scan the temporary ticket QR, then start the camera to read the plate.");
  } else {
    setStatus("Sign in on this device, then start the camera or enter the QR token manually.");
  }
})();
