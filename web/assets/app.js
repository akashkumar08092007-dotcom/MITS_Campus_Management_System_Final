const $ = (selector) => document.querySelector(selector);
let token = localStorage.getItem("mits_token") || "";
let currentRole = "";
let currentUsername = "";
let refreshTimer = null;

async function api(path, options = {}) {
  const headers = { ...(options.headers || {}) };
  if (options.body !== undefined && !headers["Content-Type"]) {
    headers["Content-Type"] = "application/json";
  }
  if (token) headers.Authorization = `Bearer ${token}`;
  const response = await fetch(path, { ...options, headers });
  let data = {};
  try { data = await response.json(); } catch (_) { /* non-JSON response */ }
  if (!response.ok) throw new Error(data.error || `HTTP ${response.status}`);
  return data;
}

function escapeHtml(value) {
  return String(value ?? "").replace(/[&<>"']/g, (character) => ({
    "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;"
  }[character]));
}

function showApp() {
  $("#login").classList.add("hidden");
  $("#app").classList.remove("hidden");
}
function showLogin() {
  $("#app").classList.add("hidden");
  $("#login").classList.remove("hidden");
}
function applyRole() {
  const admin = currentRole === "SUPER_ADMIN" || currentRole === "ADMIN";
  const superAdmin = currentRole === "SUPER_ADMIN";
  const visitorAllowed = admin || currentRole === "GATE_OPERATOR";
  $("#people").classList.toggle("hidden", !admin);
  $("#peopleNav").classList.toggle("hidden", !admin);
  $("#visitor").classList.toggle("hidden", !visitorAllowed);
  $("#visitorNav").classList.toggle("hidden", !visitorAllowed);
  $("#accounts").classList.toggle("hidden", !superAdmin);
  $("#accountsNav").classList.toggle("hidden", !superAdmin);
  $("#roleLabel").textContent = currentRole.replaceAll("_", " ");
  $("#userLabel").textContent = currentUsername || "Campus operator";
}

function renderSlots(slots) {
  const map = $("#parkingMap");
  map.innerHTML = "";
  slots.forEach((slot) => {
    const button = document.createElement("button");
    button.className = `slot ${slot.status === "OCCUPIED" ? "occupied" : ""}`;
    button.textContent = slot.id;
    button.title = `${slot.category} · ${slot.status}`;
    button.onclick = () => {
      $("#slotDetail").textContent = `${slot.id} · Zone ${slot.zone} · ${slot.category} · ${slot.status}`;
    };
    map.appendChild(button);
  });
}

function renderBranches(branches = []) {
  const host = $("#branchCounts");
  if (!branches.length) {
    host.innerHTML = '<span class="muted">No active student records.</span>';
    return;
  }
  host.innerHTML = branches.map((item) => `
    <div class="branch-pill"><b>${Number(item.inside) || 0}</b><span>${escapeHtml(item.branch)}</span></div>
  `).join("");
}

async function refreshAll() {
  const [dashboard, slots] = await Promise.all([
    api("/api/dashboard"),
    api("/api/slots")
  ]);
  const mapping = {
    peopleInside: "people_inside", students: "students", staff: "staff",
    visitors: "visitors", slotsTotal: "slots_total", slotsOccupied: "slots_occupied",
    slotsAvailable: "slots_available", pedestrianActive: "pedestrian_active"
  };
  Object.entries(mapping).forEach(([elementId, key]) => {
    $("#" + elementId).textContent = dashboard[key] ?? 0;
  });
  renderBranches(dashboard.branch_counts || []);
  renderSlots(slots);
}

function connectEvents() {
  // Poll using Authorization headers; never expose a session token in a URL.
  if (refreshTimer) window.clearInterval(refreshTimer);
  refreshTimer = window.setInterval(() => refreshAll().catch(() => {}), 8000);
}

async function loadPeople() {
  try {
    const rows = await api("/api/people");
    $("#peopleRows").innerHTML = rows.map((person) => `
      <tr>
        <td>${escapeHtml(person.name)}</td>
        <td>${escapeHtml(person.type)}</td>
        <td>${escapeHtml(person.external_id)}</td>
        <td>${escapeHtml(person.branch)}</td>
        <td>${escapeHtml(person.mobile)}</td>
        <td>${escapeHtml(person.status)}</td>
      </tr>
    `).join("") || '<tr><td colspan="6" class="muted">No records yet.</td></tr>';
  } catch (error) {
    $("#peopleRows").innerHTML = `<tr><td colspan="6">${escapeHtml(error.message)}</td></tr>`;
  }
}

function renderQr(element, value) {
  const host = $(element);
  if (!host) return;
  host.innerHTML = "";
  if (typeof QRCode === "undefined") {
    host.textContent = "QR image library did not load. The one-time token is shown above; copy it into a trusted QR generator only if required.";
    return;
  }
  new QRCode(host, { text: value, width: 160, height: 160, correctLevel: QRCode.CorrectLevel.M });
}

function displayIssuedCredential(target, result, label) {
  target.textContent = `${label}\nRecord ID: ${result.id}\nOne-time QR token:\n${result.qr_token}\n\nSave or print this token securely. It will not be shown again.`;
  if (target.id === "visitorResult") renderQr("#visitorQr", result.qr_token);
  if (target.id === "personResult") renderQr("#personQr", result.qr_token);
}

async function initSession() {
  const me = await api("/api/me");
  currentRole = me.role;
  currentUsername = localStorage.getItem("mits_username") || "Campus operator";
  applyRole();
  showApp();
  await refreshAll();
  connectEvents();
  if (currentRole === "SUPER_ADMIN") await loadUsers();
}

$("#loginForm").addEventListener("submit", async (event) => {
  event.preventDefault();
  $("#loginError").textContent = "";
  try {
    const username = $("#username").value.trim();
    const result = await api("/api/login", {
      method: "POST",
      body: JSON.stringify({ username, password: $("#password").value })
    });
    token = result.token;
    currentRole = result.role;
    currentUsername = result.username || username;
    localStorage.setItem("mits_token", token);
    localStorage.setItem("mits_username", currentUsername);
    applyRole();
    showApp();
    await refreshAll();
    connectEvents();
    if (currentRole === "SUPER_ADMIN") await loadUsers();
  } catch (error) {
    $("#loginError").textContent = error.message;
  }
});

$("#logout").onclick = async () => {
  try { await api("/api/logout", { method: "POST" }); } catch (_) { /* clear local token anyway */ }
  token = "";
  if (refreshTimer) window.clearInterval(refreshTimer);
  refreshTimer = null;
  currentRole = "";
  currentUsername = "";
  localStorage.removeItem("mits_token");
  localStorage.removeItem("mits_username");
  showLogin();
};

$("#refresh").onclick = () => refreshAll().catch((error) => alert(error.message));
$("#loadPeople").onclick = loadPeople;

$("#personCreateForm").addEventListener("submit", async (event) => {
  event.preventDefault();
  const form = event.currentTarget;
  const values = Object.fromEntries(new FormData(form));
  Object.keys(values).forEach((key) => { if (values[key] === "") delete values[key]; });
  try {
    const result = await api("/api/people", { method: "POST", body: JSON.stringify(values) });
    displayIssuedCredential($("#personResult"), result, `${values.type} created successfully.`);
    form.reset();
    await loadPeople();
    await refreshAll();
  } catch (error) {
    $("#personResult").textContent = error.message;
  }
});

$("#visitorForm").addEventListener("submit", async (event) => {
  event.preventDefault();
  const form = event.currentTarget;
  const values = Object.fromEntries(new FormData(form));
  try {
    const result = await api("/api/visitor", { method: "POST", body: JSON.stringify(values) });
    displayIssuedCredential($("#visitorResult"), result, "Visitor registered successfully.");
    form.reset();
    await refreshAll();
  } catch (error) {
    $("#visitorResult").textContent = error.message;
    $("#visitorQr").innerHTML = "";
  }
});

async function loadUsers() {
  try {
    const users = await api("/api/users");
    $("#userRows").innerHTML = users.map((user) => `
      <tr><td>${escapeHtml(user.username)}</td><td>${escapeHtml(user.role)}</td><td>${user.active ? "Yes" : "No"}</td></tr>
    `).join("") || '<tr><td colspan="3">No accounts found.</td></tr>';
  } catch (error) {
    $("#userRows").innerHTML = `<tr><td colspan="3">${escapeHtml(error.message)}</td></tr>`;
  }
}

$("#loadUsers").onclick = loadUsers;
$("#userCreateForm").addEventListener("submit", async (event) => {
  event.preventDefault();
  const values = Object.fromEntries(new FormData(event.currentTarget));
  try {
    const result = await api("/api/users", { method: "POST", body: JSON.stringify(values) });
    $("#userResult").textContent = `Account created: ${result.username} (${result.role}). Give the temporary password securely and ask the user to change it before operational deployment.`;
    event.currentTarget.reset();
    await loadUsers();
  } catch (error) {
    $("#userResult").textContent = error.message;
  }
});

const cameraStations = [
  ["Car entry QR", "car-entry.html"],
  ["Bike entry QR", "bike-entry.html"],
  ["Walking entry QR", "walk-entry.html"],
  ["Car plate station", "car-plate.html"],
  ["Bike plate station", "bike-plate.html"],
  ["Car exit QR", "car-exit.html"],
  ["Bike exit QR", "bike-exit.html"],
  ["Walking exit QR", "walk-exit.html"]
];
$("#cameraLinks").innerHTML = cameraStations.map(([label, file]) =>
  `<a class="camera-link" href="/cameras/${file}">${escapeHtml(label)} ↗</a>`
).join("");

if (token) {
  initSession().catch(() => {
    token = "";
    localStorage.removeItem("mits_token");
    localStorage.removeItem("mits_username");
    showLogin();
  });
} else {
  showLogin();
}
