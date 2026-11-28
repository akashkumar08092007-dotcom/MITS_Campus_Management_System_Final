#include "crow.h"
#include <sqlite3.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/hmac.h>
#include <openssl/crypto.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <regex>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
#include <sys/wait.h>

static std::mutex db_mutex, event_mutex;
static sqlite3* db = nullptr;
static std::vector<std::string> sse_events;
static std::string env(const char* k, const char* d) { const char* v=std::getenv(k); return v?v:d; }
static std::string hex(const unsigned char* p, size_t n) {
  std::ostringstream o; for(size_t i=0;i<n;i++) o<<std::hex<<std::setw(2)<<std::setfill('0')<<(int)p[i]; return o.str();
}
static std::string random_hex(size_t n=32) {
  std::vector<unsigned char> b(n); if(RAND_bytes(b.data(), (int)n)!=1) throw std::runtime_error("random generation failed"); return hex(b.data(),b.size());
}
static std::string sha256(const std::string& s) {
  unsigned char out[EVP_MAX_MD_SIZE]; unsigned int n=0;
  EVP_Digest(s.data(),s.size(),out,&n,EVP_sha256(),nullptr); return hex(out,n);
}
static std::string password_hash(const std::string& p, const std::string& salt) {
  unsigned char out[32]; PKCS5_PBKDF2_HMAC(p.c_str(),(int)p.size(),(const unsigned char*)salt.data(),(int)salt.size(),210000,EVP_sha256(),32,out);
  return hex(out,32);
}
static void exec_sql(const std::string& q) {
  char* err=nullptr; if(sqlite3_exec(db,q.c_str(),nullptr,nullptr,&err)!=SQLITE_OK){std::string e=err?err:"sqlite error"; sqlite3_free(err); throw std::runtime_error(e);}
}
class SqlTransaction {
public:
  SqlTransaction() {
    exec_sql("BEGIN IMMEDIATE;");
  }

  SqlTransaction(const SqlTransaction&) = delete;
  SqlTransaction& operator=(const SqlTransaction&) = delete;

  void commit() {
    exec_sql("COMMIT;");
    committed = true;
  }

  ~SqlTransaction() {
    if (!committed && db) {
      sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
  }

private:
  bool committed = false;
};
static std::string q(const crow::request& req, const std::string& key) {
  auto v=req.url_params.get(key); return v?v:"";
}
static crow::response json_response(const crow::json::wvalue& v, int code=200){ crow::response r(code,v.dump()); r.set_header("Content-Type","application/json"); return r; }
static crow::response json_error(int code,const std::string& msg){ crow::json::wvalue v; v["error"]=msg; return json_response(v,code); }
static void publish(const std::string& type) {
  std::lock_guard<std::mutex> l(event_mutex);
  crow::json::wvalue e; e["type"]=type; e["at"]=std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  sse_events.push_back(e.dump()); if(sse_events.size()>100) sse_events.erase(sse_events.begin());
}
static bool column(sqlite3_stmt* s,int i){return sqlite3_column_type(s,i)!=SQLITE_NULL;}
static std::string textcol(sqlite3_stmt* s,int i){const unsigned char* p=sqlite3_column_text(s,i); return p?(const char*)p:"";}

// Accept Indian mobile numbers and normalize them to +91XXXXXXXXXX.
// Accepted input: 10-digit number, 91XXXXXXXXXX, or +91XXXXXXXXXX.
// Spaces, hyphens and parentheses are ignored.
static std::string normalize_indian_mobile(const std::string& input) {
  std::string digits;
  bool plus_seen = false;
  for (size_t i = 0; i < input.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(input[i]);
    if (c >= '0' && c <= '9') {
      digits.push_back(static_cast<char>(c));
    } else if (c == '+' && i == 0 && !plus_seen) {
      plus_seen = true;
    } else if (c == ' ' || c == '-' || c == '(' || c == ')' || c == '\t') {
      continue;
    } else {
      return "";
    }
  }
  if (digits.size() == 12 && digits.compare(0, 2, "91") == 0) {
    digits.erase(0, 2);
  } else if (digits.size() != 10) {
    return "";
  }
  if (digits.empty() || digits[0] < '6' || digits[0] > '9') return "";
  return "+91" + digits;
}
static std::string normalize_indian_plate(const std::string& input) {
  std::string plate;
  for (unsigned char c : input) {
    if (std::isalnum(c)) plate.push_back(static_cast<char>(std::toupper(c)));
    else if (c == ' ' || c == '-' || c == '\t' || c == '\r' || c == '\n') continue;
    else return "";
  }
  static const std::regex standard("^[A-Z]{2}[0-9]{1,2}[A-Z]{1,3}[0-9]{1,4}$");
  static const std::regex bharat("^[0-9]{2}BH[0-9]{4}[A-Z]{1,2}$");
  return (std::regex_match(plate, standard) || std::regex_match(plate, bharat)) ? plate : "";
}

static std::vector<unsigned char> decode_base64_image(std::string encoded) {
  auto comma = encoded.find(',');
  if (encoded.rfind("data:image/", 0) == 0) {
    if (comma == std::string::npos || encoded.substr(0, comma).find(";base64") == std::string::npos) return {};
    encoded = encoded.substr(comma + 1);
  }
  encoded.erase(std::remove_if(encoded.begin(), encoded.end(), [](unsigned char c) { return std::isspace(c); }), encoded.end());
  if (encoded.empty() || encoded.size() > 2 * 1024 * 1024 || encoded.size() % 4 != 0) return {};
  std::vector<unsigned char> decoded((encoded.size() / 4) * 3 + 4);
  int size = EVP_DecodeBlock(decoded.data(), reinterpret_cast<const unsigned char*>(encoded.data()), static_cast<int>(encoded.size()));
  if (size < 0) return {};
  while (!encoded.empty() && encoded.back() == '=') { --size; encoded.pop_back(); }
  if (size <= 0) return {};
  decoded.resize(static_cast<size_t>(size));
  return decoded;
}

static bool has_column(const char* table, const char* name);
static void migrate_sms_outbox();

static void init_db() {
  std::string path=env("MITS_DB","data/mits.db");
  auto pos=path.find_last_of('/'); if(pos!=std::string::npos) std::system(("mkdir -p \""+path.substr(0,pos)+"\"").c_str());
  if(sqlite3_open(path.c_str(),&db)!=SQLITE_OK) throw std::runtime_error("cannot open database");
  sqlite3_busy_timeout(db,5000);
  exec_sql("PRAGMA foreign_keys=ON; PRAGMA journal_mode=WAL;");
  exec_sql(R"SQL(
CREATE TABLE IF NOT EXISTS users(id INTEGER PRIMARY KEY, username TEXT UNIQUE NOT NULL, salt TEXT NOT NULL, password_hash TEXT NOT NULL, role TEXT NOT NULL CHECK(role IN ('SUPER_ADMIN','ADMIN','GATE_OPERATOR','VIEWER')), active INTEGER NOT NULL DEFAULT 1);
CREATE TABLE IF NOT EXISTS people(id INTEGER PRIMARY KEY, person_type TEXT NOT NULL CHECK(person_type IN ('STUDENT','STAFF','VISITOR')), external_id TEXT UNIQUE, full_name TEXT NOT NULL, mobile TEXT, program TEXT, branch TEXT, semester TEXT, status TEXT NOT NULL DEFAULT 'ACTIVE', purpose TEXT, meet_person TEXT, visitor_category TEXT, created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP);
CREATE TABLE IF NOT EXISTS qr_credentials(id INTEGER PRIMARY KEY, person_id INTEGER NOT NULL REFERENCES people(id), token_hash TEXT UNIQUE NOT NULL, expires_at TEXT, revoked INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS vehicles(id INTEGER PRIMARY KEY, person_id INTEGER NOT NULL REFERENCES people(id), category TEXT NOT NULL CHECK(category IN ('CAR','BIKE')), plate TEXT NOT NULL, UNIQUE(category,plate));
CREATE TABLE IF NOT EXISTS parking_slots(id TEXT PRIMARY KEY, zone TEXT NOT NULL, category TEXT NOT NULL CHECK(category IN ('CAR','BIKE')), status TEXT NOT NULL DEFAULT 'AVAILABLE');
CREATE TABLE IF NOT EXISTS parking_sessions(id INTEGER PRIMARY KEY, person_id INTEGER NOT NULL REFERENCES people(id), vehicle_id INTEGER NOT NULL REFERENCES vehicles(id), slot_id TEXT NOT NULL REFERENCES parking_slots(id), entry_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, exit_at TEXT, status TEXT NOT NULL DEFAULT 'ACTIVE');
CREATE TABLE IF NOT EXISTS pedestrian_sessions(id INTEGER PRIMARY KEY, person_id INTEGER NOT NULL REFERENCES people(id), entry_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, exit_at TEXT, status TEXT NOT NULL DEFAULT 'ACTIVE');
CREATE TABLE IF NOT EXISTS entry_drafts(id INTEGER PRIMARY KEY, token_hash TEXT UNIQUE NOT NULL, person_id INTEGER NOT NULL REFERENCES people(id), category TEXT NOT NULL CHECK(category IN ('CAR','BIKE')), created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, expires_at TEXT NOT NULL, used_at TEXT, ocr_attempts INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS ocr_results(id INTEGER PRIMARY KEY, token_hash TEXT UNIQUE NOT NULL, draft_id INTEGER NOT NULL REFERENCES entry_drafts(id), plate TEXT NOT NULL, created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, expires_at TEXT NOT NULL, used_at TEXT);
CREATE INDEX IF NOT EXISTS idx_entry_drafts_expiry ON entry_drafts(expires_at,used_at);
CREATE INDEX IF NOT EXISTS idx_ocr_results_expiry ON ocr_results(expires_at,used_at);
CREATE TABLE IF NOT EXISTS sms_outbox(id INTEGER PRIMARY KEY, person_id INTEGER REFERENCES people(id), destination TEXT NOT NULL, body TEXT NOT NULL, status TEXT NOT NULL DEFAULT 'QUEUED', retry_count INTEGER NOT NULL DEFAULT 0, created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, sent_at TEXT, last_error TEXT, claim_token TEXT, claimed_at TEXT);
CREATE TABLE IF NOT EXISTS audit_log(id INTEGER PRIMARY KEY, actor TEXT, action TEXT NOT NULL, detail TEXT, created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP);
CREATE TABLE IF NOT EXISTS sessions(token_hash TEXT PRIMARY KEY, user_id INTEGER NOT NULL REFERENCES users(id), expires_at INTEGER NOT NULL);
)SQL");
  migrate_sms_outbox();
  if (!has_column("entry_drafts", "ocr_attempts")) exec_sql("ALTER TABLE entry_drafts ADD COLUMN ocr_attempts INTEGER NOT NULL DEFAULT 0");
  // 10 car slots A1-A10, 45 bike slots B1-J5.
  for(int i=1;i<=10;i++) { sqlite3_stmt* s=nullptr; sqlite3_prepare_v2(db,"INSERT OR IGNORE INTO parking_slots(id,zone,category) VALUES(?, 'A','CAR')",-1,&s,nullptr); std::string id="A"+std::to_string(i); sqlite3_bind_text(s,1,id.c_str(),-1,SQLITE_TRANSIENT); sqlite3_step(s); sqlite3_finalize(s); }
  for(char z='B';z<='J';z++) for(int i=1;i<=5;i++) { sqlite3_stmt* s=nullptr; sqlite3_prepare_v2(db,"INSERT OR IGNORE INTO parking_slots(id,zone,category) VALUES(?,?,'BIKE')",-1,&s,nullptr); std::string id=std::string(1,z)+std::to_string(i), zone(1,z); sqlite3_bind_text(s,1,id.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,2,zone.c_str(),-1,SQLITE_TRANSIENT); sqlite3_step(s); sqlite3_finalize(s); }
  sqlite3_stmt* check=nullptr; sqlite3_prepare_v2(db,"SELECT COUNT(*) FROM users",-1,&check,nullptr); sqlite3_step(check); int count=sqlite3_column_int(check,0); sqlite3_finalize(check);
  if(count==0) {
    std::string user=env("MITS_ADMIN_USER","admin");
    std::string pass=env("MITS_ADMIN_PASSWORD","");
    if (pass.empty() || pass == "ChangeThisImmediately!42") pass = random_hex(18);
    std::string salt=random_hex(16), hash=password_hash(pass,salt);
    sqlite3_stmt* s=nullptr; sqlite3_prepare_v2(db,"INSERT INTO users(username,salt,password_hash,role) VALUES(?,?,?,'SUPER_ADMIN')",-1,&s,nullptr);
    sqlite3_bind_text(s,1,user.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,2,salt.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,3,hash.c_str(),-1,SQLITE_TRANSIENT); sqlite3_step(s); sqlite3_finalize(s);
    std::cerr<<"Initial Super Admin created. Username: "<<user<<" Password: "<<pass<<"\nCHANGE IT BEFORE SHARING THIS SERVER.\n";
  }
}
static std::string bearer(const crow::request& r) {
  auto h=r.get_header_value("Authorization"); const std::string p="Bearer "; return h.rfind(p,0)==0?h.substr(p.size()):"";
}
// Android SMS gateway uses its own bearer token, separate from dashboard login.
static bool sms_gateway_authorized(const crow::request& r) {
  const std::string configured = env("MITS_SMS_GATEWAY_TOKEN", "");
  const std::string auth = r.get_header_value("Authorization");
  const std::string prefix = "Bearer ";
  const std::string supplied = auth.compare(0, prefix.size(), prefix) == 0
      ? auth.substr(prefix.size()) : "";
  if (configured.empty() || supplied.empty()) return false;
  const std::string expected_hash = sha256(configured);
  const std::string supplied_hash = sha256(supplied);
  return expected_hash.size() == supplied_hash.size() &&
      CRYPTO_memcmp(expected_hash.data(), supplied_hash.data(), expected_hash.size()) == 0;
}

static bool has_column(const char* table, const char* name) {
  std::string sql = std::string("PRAGMA table_info(") + table + ")";
  sqlite3_stmt* s = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) return false;
  bool found = false;
  while (sqlite3_step(s) == SQLITE_ROW) {
    if (textcol(s, 1) == name) { found = true; break; }
  }
  sqlite3_finalize(s);
  return found;
}

static void migrate_sms_outbox() {
  // Some earlier project builds used message_id/session_id instead of an integer id.
  // Preserve that table intact and import only the transferable queue fields.
  const bool current_queue_schema = has_column("sms_outbox", "id") &&
      has_column("sms_outbox", "destination") && has_column("sms_outbox", "body") &&
      has_column("sms_outbox", "status") && has_column("sms_outbox", "retry_count");
  if (!current_queue_schema) {
    std::string archive = "sms_outbox_legacy_archive";
    sqlite3_stmt* check = nullptr;
    int suffix = 2;
    while (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?", -1, &check, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(check, 1, archive.c_str(), -1, SQLITE_TRANSIENT);
      bool exists = sqlite3_step(check) == SQLITE_ROW;
      sqlite3_finalize(check); check = nullptr;
      if (!exists) break;
      archive = "sms_outbox_legacy_archive_" + std::to_string(suffix++);
    }
    exec_sql("ALTER TABLE sms_outbox RENAME TO " + archive);
    exec_sql("CREATE TABLE sms_outbox(id INTEGER PRIMARY KEY, person_id INTEGER REFERENCES people(id), destination TEXT NOT NULL, body TEXT NOT NULL, status TEXT NOT NULL DEFAULT 'QUEUED', retry_count INTEGER NOT NULL DEFAULT 0, created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, sent_at TEXT, last_error TEXT, claim_token TEXT, claimed_at TEXT)");
    const std::string src = archive;
    const std::string person = has_column(src.c_str(), "person_id") ? "person_id" : "NULL";
    const std::string destination = has_column(src.c_str(), "destination") ? "COALESCE(destination,'')" : "''";
    const std::string body = has_column(src.c_str(), "body") ? "COALESCE(body,'')" : "''";
    const std::string status = has_column(src.c_str(), "status") ? "COALESCE(status,'QUEUED')" : "'QUEUED'";
    const std::string retries = has_column(src.c_str(), "retry_count") ? "COALESCE(retry_count,0)" : "0";
    const std::string created = has_column(src.c_str(), "created_at") ? "COALESCE(created_at,CURRENT_TIMESTAMP)" : "CURRENT_TIMESTAMP";
    const std::string sent = has_column(src.c_str(), "sent_at") ? "sent_at" : "NULL";
    const std::string error = has_column(src.c_str(), "last_error") ? "last_error" : "NULL";
    if (has_column(src.c_str(), "destination") && has_column(src.c_str(), "body")) {
      exec_sql("INSERT INTO sms_outbox(person_id,destination,body,status,retry_count,created_at,sent_at,last_error) SELECT " + person + "," + destination + "," + body + "," + status + "," + retries + "," + created + "," + sent + "," + error + " FROM " + src + " WHERE " + destination + "<>'' AND " + body + "<>''");
    }
    std::cerr << "Archived prior SMS queue schema as " << archive << ". Check it before enabling automatic SMS.\n";
  }
  if (!has_column("sms_outbox", "claim_token"))
    exec_sql("ALTER TABLE sms_outbox ADD COLUMN claim_token TEXT");
  if (!has_column("sms_outbox", "claimed_at"))
    exec_sql("ALTER TABLE sms_outbox ADD COLUMN claimed_at TEXT");
  exec_sql("DROP INDEX IF EXISTS idx_sms_outbox_status_id");
  exec_sql("CREATE INDEX IF NOT EXISTS idx_sms_outbox_status_id ON sms_outbox(status,id)");
}

static std::string role_for(const crow::request& r) {
  std::string t=bearer(r); if(t.empty()) return "";
  // All requests share one SQLite connection. Serialize token lookups with every
  // other database operation to prevent concurrent statement use on that handle.
  std::lock_guard<std::mutex> db_lock(db_mutex);
  sqlite3_stmt* s=nullptr;
  if(sqlite3_prepare_v2(db,"SELECT u.role FROM sessions x JOIN users u ON u.id=x.user_id WHERE x.token_hash=? AND x.expires_at>? AND u.active=1",-1,&s,nullptr)!=SQLITE_OK) return "";
  std::string th=sha256(t); sqlite3_bind_text(s,1,th.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_int64(s,2,(sqlite3_int64)std::time(nullptr));
  std::string role; if(sqlite3_step(s)==SQLITE_ROW) role=textcol(s,0); sqlite3_finalize(s); return role;
}
static bool allowed(const std::string& role,const std::string& action) {
  if(role=="SUPER_ADMIN") return true;
  if(role=="ADMIN") return action!="SYSTEM";
  if(role=="GATE_OPERATOR") return action=="GATE" || action=="VISITOR";
  return false;
}
int main() {
 try {
  init_db();
  crow::SimpleApp app;
  CROW_ROUTE(app,"/api/health").methods("GET"_method)([]{ crow::json::wvalue v; v["status"]="ok"; v["service"]="MITS Campus Management"; return json_response(v); });
  CROW_ROUTE(app,"/api/login").methods("POST"_method)([](const crow::request& r){
    auto b=crow::json::load(r.body); if(!b || !b.has("username") || !b.has("password")) return json_error(400,"username and password required");
    std::lock_guard<std::mutex> l(db_mutex); sqlite3_stmt* s=nullptr; sqlite3_prepare_v2(db,"SELECT id,salt,password_hash,role FROM users WHERE username=? AND active=1",-1,&s,nullptr);
    std::string u=b["username"].s(), p=b["password"].s(); sqlite3_bind_text(s,1,u.c_str(),-1,SQLITE_TRANSIENT);
    if(sqlite3_step(s)!=SQLITE_ROW){sqlite3_finalize(s);return json_error(401,"invalid credentials");}
    int id=sqlite3_column_int(s,0); std::string salt=textcol(s,1), expected=textcol(s,2), role=textcol(s,3); sqlite3_finalize(s);
    if(password_hash(p,salt)!=expected) return json_error(401,"invalid credentials");
    std::string token=random_hex(32), th=sha256(token); sqlite3_prepare_v2(db,"INSERT INTO sessions(token_hash,user_id,expires_at) VALUES(?,?,?)",-1,&s,nullptr);
    sqlite3_bind_text(s,1,th.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_int(s,2,id); int hours=8; try { hours=std::stoi(env("MITS_SESSION_HOURS","8")); } catch (...) { hours=8; }
    if(hours<1 || hours>168) hours=8;
    sqlite3_bind_int64(s,3,(sqlite3_int64)std::time(nullptr)+(sqlite3_int64)hours*3600); sqlite3_step(s); sqlite3_finalize(s);
    crow::json::wvalue out; out["token"]=token; out["role"]=role; out["username"]=u; return json_response(out);
  });
  CROW_ROUTE(app,"/api/me").methods("GET"_method)([](const crow::request& r){ auto role=role_for(r); if(role.empty()) return json_error(401,"login required"); crow::json::wvalue v; v["role"]=role; return json_response(v); });
  CROW_ROUTE(app,"/api/logout").methods("POST"_method)([](const crow::request& r){
    std::string token=bearer(r); if(token.empty()) return json_error(401,"login required");
    std::lock_guard<std::mutex> lock(db_mutex); sqlite3_stmt* s=nullptr;
    if(sqlite3_prepare_v2(db,"DELETE FROM sessions WHERE token_hash=?",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not sign out");
    std::string th=sha256(token); sqlite3_bind_text(s,1,th.c_str(),-1,SQLITE_TRANSIENT); sqlite3_step(s); sqlite3_finalize(s);
    crow::json::wvalue out; out["signed_out"]=true; return json_response(out);
  });
  CROW_ROUTE(app,"/api/dashboard").methods("GET"_method)([](const crow::request& r){
    auto role=role_for(r); if(role.empty()) return json_error(401,"login required");
    crow::json::wvalue v; std::lock_guard<std::mutex> l(db_mutex);
    auto count=[&](const char* sql){sqlite3_stmt*s=nullptr;sqlite3_prepare_v2(db,sql,-1,&s,nullptr);sqlite3_step(s);int n=sqlite3_column_int(s,0);sqlite3_finalize(s);return n;};
    v["people_inside"]=count("SELECT COUNT(DISTINCT person_id) FROM (SELECT person_id FROM parking_sessions WHERE status='ACTIVE' UNION SELECT person_id FROM pedestrian_sessions WHERE status='ACTIVE')");
    v["students"]=count("SELECT COUNT(DISTINCT p.id) FROM people p WHERE p.person_type='STUDENT' AND p.id IN (SELECT person_id FROM parking_sessions WHERE status='ACTIVE' UNION SELECT person_id FROM pedestrian_sessions WHERE status='ACTIVE')");
    v["staff"]=count("SELECT COUNT(DISTINCT p.id) FROM people p WHERE p.person_type='STAFF' AND p.id IN (SELECT person_id FROM parking_sessions WHERE status='ACTIVE' UNION SELECT person_id FROM pedestrian_sessions WHERE status='ACTIVE')");
    v["visitors"]=count("SELECT COUNT(DISTINCT p.id) FROM people p WHERE p.person_type='VISITOR' AND p.id IN (SELECT person_id FROM parking_sessions WHERE status='ACTIVE' UNION SELECT person_id FROM pedestrian_sessions WHERE status='ACTIVE')");
    v["slots_total"]=count("SELECT COUNT(*) FROM parking_slots");
    v["slots_occupied"]=count("SELECT COUNT(*) FROM parking_slots WHERE status='OCCUPIED'");
    v["slots_available"]=count("SELECT COUNT(*) FROM parking_slots WHERE status='AVAILABLE'");
    v["car_active"]=count("SELECT COUNT(*) FROM parking_sessions WHERE status='ACTIVE' AND vehicle_id IN (SELECT id FROM vehicles WHERE category='CAR')");
    v["bike_active"]=count("SELECT COUNT(*) FROM parking_sessions WHERE status='ACTIVE' AND vehicle_id IN (SELECT id FROM vehicles WHERE category='BIKE')");
    v["pedestrian_active"]=count("SELECT COUNT(*) FROM pedestrian_sessions WHERE status='ACTIVE'");
    crow::json::wvalue::list branches;
    sqlite3_stmt* bs=nullptr;
    const char* branch_sql = "SELECT COALESCE(NULLIF(p.branch,''),'Unassigned'),COUNT(DISTINCT p.id) FROM people p WHERE p.person_type='STUDENT' AND p.id IN (SELECT person_id FROM parking_sessions WHERE status='ACTIVE' UNION SELECT person_id FROM pedestrian_sessions WHERE status='ACTIVE') GROUP BY 1 ORDER BY 1";
    if (sqlite3_prepare_v2(db,branch_sql,-1,&bs,nullptr)==SQLITE_OK) {
      while (sqlite3_step(bs)==SQLITE_ROW) { crow::json::wvalue item; item["branch"]=textcol(bs,0); item["inside"]=sqlite3_column_int(bs,1); branches.push_back(std::move(item)); }
      sqlite3_finalize(bs);
    }
    v["branch_counts"]=std::move(branches);
    return json_response(v);
  });
  CROW_ROUTE(app,"/api/slots").methods("GET"_method)([](const crow::request& r){
    if(role_for(r).empty()) return json_error(401,"login required");
    crow::json::wvalue::list a; std::lock_guard<std::mutex> l(db_mutex); sqlite3_stmt*s=nullptr;
    sqlite3_prepare_v2(db,"SELECT id,zone,category,status FROM parking_slots ORDER BY zone,id",-1,&s,nullptr);
    while(sqlite3_step(s)==SQLITE_ROW){crow::json::wvalue x; x["id"]=textcol(s,0);x["zone"]=textcol(s,1);x["category"]=textcol(s,2);x["status"]=textcol(s,3);a.push_back(std::move(x));}
    sqlite3_finalize(s); return json_response(crow::json::wvalue(a));
  });
  CROW_ROUTE(app,"/api/users").methods("GET"_method)([](const crow::request& r){
    if (role_for(r) != "SUPER_ADMIN") return json_error(403,"super administrator access required");
    crow::json::wvalue::list rows; std::lock_guard<std::mutex> lock(db_mutex); sqlite3_stmt* s=nullptr;
    if (sqlite3_prepare_v2(db,"SELECT id,username,role,active FROM users ORDER BY id",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not load users");
    while (sqlite3_step(s)==SQLITE_ROW) { crow::json::wvalue row; row["id"]=sqlite3_column_int(s,0); row["username"]=textcol(s,1); row["role"]=textcol(s,2); row["active"]=sqlite3_column_int(s,3)!=0; rows.push_back(std::move(row)); }
    sqlite3_finalize(s); return json_response(crow::json::wvalue(rows));
  });
  CROW_ROUTE(app,"/api/users").methods("POST"_method)([](const crow::request& r){
    if (role_for(r) != "SUPER_ADMIN") return json_error(403,"super administrator access required");
    auto b=crow::json::load(r.body); if(!b || !b.has("username") || !b.has("password") || !b.has("role")) return json_error(400,"username, password and role required");
    std::string username,password,role;
    try { username=b["username"].s(); password=b["password"].s(); role=b["role"].s(); } catch (...) { return json_error(400,"user fields must be strings"); }
    if (username.size()<3 || username.size()>40 || password.size()<12 || password.size()>200) return json_error(400,"username must be 3-40 characters and password at least 12 characters");
    if (role!="ADMIN" && role!="GATE_OPERATOR" && role!="VIEWER") return json_error(400,"role must be ADMIN, GATE_OPERATOR or VIEWER");
    for (unsigned char c : username) if (!(std::isalnum(c) || c=='_' || c=='-' || c=='.')) return json_error(400,"username may contain letters, numbers, dot, underscore or hyphen only");
    std::lock_guard<std::mutex> lock(db_mutex); sqlite3_stmt* s=nullptr;
    std::string salt=random_hex(16), hash=password_hash(password,salt);
    if (sqlite3_prepare_v2(db,"INSERT INTO users(username,salt,password_hash,role) VALUES(?,?,?,?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not create user");
    sqlite3_bind_text(s,1,username.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,2,salt.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,3,hash.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,4,role.c_str(),-1,SQLITE_TRANSIENT);
    int rc=sqlite3_step(s); sqlite3_finalize(s); if(rc!=SQLITE_DONE) return json_error(409,"username already exists or could not be created");
    crow::json::wvalue out; out["created"]=true; out["username"]=username; out["role"]=role; publish("users"); return json_response(out,201);
  });
  CROW_ROUTE(app,"/api/people").methods("GET"_method)([](const crow::request& r){
    auto role=role_for(r); if(!allowed(role,"ADMIN")) return json_error(403,"admin access required");
    crow::json::wvalue::list a; std::lock_guard<std::mutex> l(db_mutex); sqlite3_stmt*s=nullptr;
    sqlite3_prepare_v2(db,"SELECT id,person_type,COALESCE(external_id,''),full_name,COALESCE(mobile,''),COALESCE(branch,''),status FROM people ORDER BY id DESC LIMIT 500",-1,&s,nullptr);
    while(sqlite3_step(s)==SQLITE_ROW){crow::json::wvalue x;x["id"]=sqlite3_column_int(s,0);x["type"]=textcol(s,1);x["external_id"]=textcol(s,2);x["name"]=textcol(s,3);x["mobile"]=textcol(s,4);x["branch"]=textcol(s,5);x["status"]=textcol(s,6);a.push_back(std::move(x));}
    sqlite3_finalize(s); return json_response(crow::json::wvalue(a));
  });
  CROW_ROUTE(app,"/api/people").methods("POST"_method)([](const crow::request& r){
    auto role=role_for(r); if(!allowed(role,"ADMIN")) return json_error(403,"admin access required");
    auto b=crow::json::load(r.body); if(!b || !b.has("name") || !b.has("type")) return json_error(400,"name and type required");
    std::string type,name,external_id,mobile_input,program,branch,semester;
    try { type=b["type"].s(); name=b["name"].s(); if(b.has("external_id")) external_id=b["external_id"].s(); if(b.has("mobile")) mobile_input=b["mobile"].s(); if(b.has("program")) program=b["program"].s(); if(b.has("branch")) branch=b["branch"].s(); if(b.has("semester")) semester=b["semester"].s(); }
    catch (...) { return json_error(400,"person fields must be strings"); }
    if(type!="STUDENT" && type!="STAFF") return json_error(400,"type must be STUDENT or STAFF; use visitor registration for visitors");
    if(name.empty() || name.size()>120 || external_id.size()>80 || program.size()>100 || branch.size()>100 || semester.size()>20) return json_error(400,"invalid person details or field length");
    std::string mobile;
    if(!mobile_input.empty()) { mobile=normalize_indian_mobile(mobile_input); if(mobile.empty()) return json_error(400,"mobile must be a valid Indian number"); }
    std::lock_guard<std::mutex> lock(db_mutex);
    try {
      SqlTransaction tx; sqlite3_stmt* s=nullptr;
      const char* sql="INSERT INTO people(person_type,external_id,full_name,mobile,program,branch,semester) VALUES(?,?,?,?,?,?,?)";
      if(sqlite3_prepare_v2(db,sql,-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not prepare person record");
      sqlite3_bind_text(s,1,type.c_str(),-1,SQLITE_TRANSIENT);
      if(external_id.empty()) sqlite3_bind_null(s,2); else sqlite3_bind_text(s,2,external_id.c_str(),-1,SQLITE_TRANSIENT);
      sqlite3_bind_text(s,3,name.c_str(),-1,SQLITE_TRANSIENT);
      if(mobile.empty()) sqlite3_bind_null(s,4); else sqlite3_bind_text(s,4,mobile.c_str(),-1,SQLITE_TRANSIENT);
      if(program.empty()) sqlite3_bind_null(s,5); else sqlite3_bind_text(s,5,program.c_str(),-1,SQLITE_TRANSIENT);
      if(branch.empty()) sqlite3_bind_null(s,6); else sqlite3_bind_text(s,6,branch.c_str(),-1,SQLITE_TRANSIENT);
      if(semester.empty()) sqlite3_bind_null(s,7); else sqlite3_bind_text(s,7,semester.c_str(),-1,SQLITE_TRANSIENT);
      if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(409,"person could not be created; check duplicate ID"); }
      int id=(int)sqlite3_last_insert_rowid(db); sqlite3_finalize(s);
      std::string token=random_hex(32),th=sha256(token);
      if(sqlite3_prepare_v2(db,"INSERT INTO qr_credentials(person_id,token_hash) VALUES(?,?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not prepare QR credential");
      sqlite3_bind_int(s,1,id); sqlite3_bind_text(s,2,th.c_str(),-1,SQLITE_TRANSIENT);
      if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(500,"could not create QR credential"); } sqlite3_finalize(s);
      tx.commit(); crow::json::wvalue out; out["id"]=id; out["qr_token"]=token; out["person_type"]=type; out["warning"]="QR token is shown once. Store it securely."; publish("people"); return json_response(out,201);
    } catch(const std::exception&) { return json_error(500,"person registration transaction failed"); }
  });
  CROW_ROUTE(app,"/api/visitor").methods("POST"_method)([](const crow::request& r){
    auto role=role_for(r); if(!allowed(role,"VISITOR")) return json_error(403,"visitor registration not permitted");
    auto b=crow::json::load(r.body); if(!b || !b.has("name") || !b.has("mobile") || !b.has("purpose") || !b.has("meet_person")) return json_error(400,"name, mobile, purpose and meet_person required");
    std::string name,mobile_input,purpose,meet,category,plate_input,vehicle_category;
    try { name=b["name"].s(); mobile_input=b["mobile"].s(); purpose=b["purpose"].s(); meet=b["meet_person"].s(); if(b.has("visitor_category")) category=b["visitor_category"].s(); if(b.has("vehicle_number")) plate_input=b["vehicle_number"].s(); if(b.has("vehicle_category")) vehicle_category=b["vehicle_category"].s(); }
    catch (...) { return json_error(400,"visitor fields must be strings"); }
    if(name.empty() || purpose.empty() || meet.empty() || name.size()>120 || purpose.size()>240 || meet.size()>120) return json_error(400,"visitor details are required and must be within the allowed length");
    std::string mobile=normalize_indian_mobile(mobile_input); if(mobile.empty()) return json_error(400,"valid Indian mobile number required");
    std::string plate;
    if(!plate_input.empty()) { plate=normalize_indian_plate(plate_input); if(plate.empty()) return json_error(400,"invalid Indian vehicle registration number"); if(vehicle_category!="CAR" && vehicle_category!="BIKE") return json_error(400,"vehicle_category must be CAR or BIKE when a vehicle number is supplied"); }
    std::lock_guard<std::mutex> lock(db_mutex);
    try {
      SqlTransaction tx; sqlite3_stmt* s=nullptr;
      if(sqlite3_prepare_v2(db,"INSERT INTO people(person_type,full_name,mobile,purpose,meet_person,visitor_category) VALUES('VISITOR',?,?,?,?,?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not prepare visitor registration");
      sqlite3_bind_text(s,1,name.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,2,mobile.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,3,purpose.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,4,meet.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,5,category.c_str(),-1,SQLITE_TRANSIENT);
      if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(409,"visitor could not be saved"); }
      int id=(int)sqlite3_last_insert_rowid(db); sqlite3_finalize(s);
      if(!plate.empty()) {
        if(sqlite3_prepare_v2(db,"INSERT INTO vehicles(person_id,category,plate) VALUES(?,?,?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not prepare visitor vehicle");
        sqlite3_bind_int(s,1,id); sqlite3_bind_text(s,2,vehicle_category.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,3,plate.c_str(),-1,SQLITE_TRANSIENT);
        if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(409,"vehicle number is already registered"); } sqlite3_finalize(s);
      }
      std::string token=random_hex(32),th=sha256(token);
      if(sqlite3_prepare_v2(db,"INSERT INTO qr_credentials(person_id,token_hash) VALUES(?,?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not prepare visitor QR");
      sqlite3_bind_int(s,1,id); sqlite3_bind_text(s,2,th.c_str(),-1,SQLITE_TRANSIENT);
      if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(500,"could not issue visitor QR"); } sqlite3_finalize(s);
      tx.commit(); crow::json::wvalue out; out["id"]=id; out["qr_token"]=token; out["person_type"]="VISITOR"; publish("visitor"); return json_response(out,201);
    } catch(const std::exception&) { return json_error(500,"visitor registration transaction failed"); }
  });
  // The QR station creates a short-lived entry ticket; the separate plate station
  // scans that ticket and completes allocation after server-side OCR validation.
  CROW_ROUTE(app,"/api/entry/prepare").methods("POST"_method)([](const crow::request& r){
    auto role=role_for(r); if(!allowed(role,"GATE")) return json_error(403,"gate access required");
    auto b=crow::json::load(r.body); if(!b || !b.has("mode") || !b.has("qr_token")) return json_error(400,"mode and qr_token required");
    std::string mode,token; try { mode=b["mode"].s(); token=b["qr_token"].s(); } catch (...) { return json_error(400,"mode and qr_token must be strings"); }
    if(mode!="CAR" && mode!="BIKE") return json_error(400,"mode must be CAR or BIKE");
    if(token.empty() || token.size()>2048) return json_error(400,"invalid QR token");
    std::lock_guard<std::mutex> lock(db_mutex);
    try {
      SqlTransaction tx; sqlite3_stmt* s=nullptr; std::string th=sha256(token);
      const char* identity_sql="SELECT p.id,p.full_name,p.person_type FROM qr_credentials q JOIN people p ON p.id=q.person_id WHERE q.token_hash=? AND q.revoked=0 AND (q.expires_at IS NULL OR q.expires_at>CURRENT_TIMESTAMP) AND p.status='ACTIVE'";
      if(sqlite3_prepare_v2(db,identity_sql,-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not validate identity");
      sqlite3_bind_text(s,1,th.c_str(),-1,SQLITE_TRANSIENT);
      if(sqlite3_step(s)!=SQLITE_ROW) { sqlite3_finalize(s); return json_error(401,"QR is invalid, expired or revoked"); }
      int person_id=sqlite3_column_int(s,0); std::string name=textcol(s,1),person_type=textcol(s,2); sqlite3_finalize(s);
      if(sqlite3_prepare_v2(db,"SELECT 1 FROM pedestrian_sessions WHERE person_id=? AND status='ACTIVE' UNION SELECT 1 FROM parking_sessions WHERE person_id=? AND status='ACTIVE' LIMIT 1",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not check active campus session");
      sqlite3_bind_int(s,1,person_id); sqlite3_bind_int(s,2,person_id); bool active=sqlite3_step(s)==SQLITE_ROW; sqlite3_finalize(s);
      if(active) return json_error(409,"person already has an active campus session");
      std::string entry_token=random_hex(32),entry_hash=sha256(entry_token);
      if(sqlite3_prepare_v2(db,"INSERT INTO entry_drafts(token_hash,person_id,category,expires_at) VALUES(?,?,?,datetime('now','+5 minutes'))",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not create entry ticket");
      sqlite3_bind_text(s,1,entry_hash.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_int(s,2,person_id); sqlite3_bind_text(s,3,mode.c_str(),-1,SQLITE_TRANSIENT);
      if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(500,"could not create entry ticket"); } sqlite3_finalize(s);
      tx.commit(); crow::json::wvalue out; out["entry_token"]=entry_token; out["person_name"]=name; out["person_type"]=person_type; out["mode"]=mode; out["expires_in_seconds"]=300; return json_response(out,201);
    } catch(const std::exception&) { return json_error(500,"entry preparation failed"); }
  });

  CROW_ROUTE(app,"/api/entry/complete").methods("POST"_method)([](const crow::request& r){
    auto role=role_for(r); if(!allowed(role,"GATE")) return json_error(403,"gate access required");
    auto b=crow::json::load(r.body); if(!b || !b.has("entry_token") || !b.has("ocr_token")) return json_error(400,"entry_token and OCR-issued ocr_token required");
    std::string entry_token,ocr_token; try { entry_token=b["entry_token"].s(); ocr_token=b["ocr_token"].s(); } catch (...) { return json_error(400,"entry and OCR tokens must be strings"); }
    if(entry_token.empty() || entry_token.size()>2048 || ocr_token.empty() || ocr_token.size()>2048) return json_error(400,"invalid entry or OCR token");
    std::lock_guard<std::mutex> lock(db_mutex);
    try {
      SqlTransaction tx; sqlite3_stmt* s=nullptr; std::string ticket_hash=sha256(entry_token),ocr_hash=sha256(ocr_token);
      const char* draft_sql="SELECT d.id,d.person_id,d.category,p.full_name,p.person_type,COALESCE(p.branch,''),COALESCE(p.mobile,''),o.id,o.plate FROM entry_drafts d JOIN people p ON p.id=d.person_id JOIN ocr_results o ON o.draft_id=d.id WHERE d.token_hash=? AND d.used_at IS NULL AND d.expires_at>CURRENT_TIMESTAMP AND p.status='ACTIVE' AND o.token_hash=? AND o.used_at IS NULL AND o.expires_at>CURRENT_TIMESTAMP";
      if(sqlite3_prepare_v2(db,draft_sql,-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not validate entry and OCR tickets");
      sqlite3_bind_text(s,1,ticket_hash.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,2,ocr_hash.c_str(),-1,SQLITE_TRANSIENT);
      if(sqlite3_step(s)!=SQLITE_ROW) { sqlite3_finalize(s); return json_error(409,"entry ticket or OCR result is invalid, expired or already used"); }
      int draft_id=sqlite3_column_int(s,0),person_id=sqlite3_column_int(s,1),ocr_result_id=sqlite3_column_int(s,7); std::string mode=textcol(s,2),name=textcol(s,3),person_type=textcol(s,4),branch=textcol(s,5),mobile=textcol(s,6),plate=textcol(s,8); sqlite3_finalize(s);
      if(sqlite3_prepare_v2(db,"SELECT 1 FROM pedestrian_sessions WHERE person_id=? AND status='ACTIVE' UNION SELECT 1 FROM parking_sessions WHERE person_id=? AND status='ACTIVE' LIMIT 1",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not check active campus session");
      sqlite3_bind_int(s,1,person_id); sqlite3_bind_int(s,2,person_id); bool active=sqlite3_step(s)==SQLITE_ROW; sqlite3_finalize(s); if(active) return json_error(409,"person already has an active campus session");
      int vehicle_id=0;
      if(sqlite3_prepare_v2(db,"SELECT id,person_id FROM vehicles WHERE category=? AND plate=?",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not inspect vehicle record");
      sqlite3_bind_text(s,1,mode.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,2,plate.c_str(),-1,SQLITE_TRANSIENT);
      if(sqlite3_step(s)==SQLITE_ROW) { vehicle_id=sqlite3_column_int(s,0); int owner=sqlite3_column_int(s,1); sqlite3_finalize(s); if(owner!=person_id) return json_error(409,"vehicle number is registered to another person"); }
      else { sqlite3_finalize(s); if(sqlite3_prepare_v2(db,"INSERT INTO vehicles(person_id,category,plate) VALUES(?,?,?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not prepare vehicle record"); sqlite3_bind_int(s,1,person_id); sqlite3_bind_text(s,2,mode.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,3,plate.c_str(),-1,SQLITE_TRANSIENT); if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(409,"vehicle could not be registered"); } vehicle_id=(int)sqlite3_last_insert_rowid(db); sqlite3_finalize(s); }
      if(sqlite3_prepare_v2(db,"SELECT 1 FROM parking_sessions WHERE vehicle_id=? AND status='ACTIVE' LIMIT 1",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not check active vehicle session");
      sqlite3_bind_int(s,1,vehicle_id); bool vehicle_active=sqlite3_step(s)==SQLITE_ROW; sqlite3_finalize(s); if(vehicle_active) return json_error(409,"vehicle already has an active parking session");
      if(sqlite3_prepare_v2(db,"SELECT id FROM parking_slots WHERE category=? AND status='AVAILABLE' ORDER BY (SELECT COUNT(*) FROM parking_slots x WHERE x.zone=parking_slots.zone AND x.status='OCCUPIED'),zone,id LIMIT 1",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not allocate parking slot");
      sqlite3_bind_text(s,1,mode.c_str(),-1,SQLITE_TRANSIENT); if(sqlite3_step(s)!=SQLITE_ROW) { sqlite3_finalize(s); return json_error(409,"no available parking slots"); } std::string slot=textcol(s,0); sqlite3_finalize(s);
      if(sqlite3_prepare_v2(db,"UPDATE parking_slots SET status='OCCUPIED' WHERE id=? AND category=? AND status='AVAILABLE'",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not reserve parking slot");
      sqlite3_bind_text(s,1,slot.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,2,mode.c_str(),-1,SQLITE_TRANSIENT); bool reserved=sqlite3_step(s)==SQLITE_DONE && sqlite3_changes(db)==1; sqlite3_finalize(s); if(!reserved) return json_error(409,"parking slot was taken; retry with a fresh entry ticket");
      if(sqlite3_prepare_v2(db,"INSERT INTO parking_sessions(person_id,vehicle_id,slot_id) VALUES(?,?,?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not create parking session");
      sqlite3_bind_int(s,1,person_id); sqlite3_bind_int(s,2,vehicle_id); sqlite3_bind_text(s,3,slot.c_str(),-1,SQLITE_TRANSIENT); if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(409,"parking session could not be recorded"); } sqlite3_finalize(s);
      if(sqlite3_prepare_v2(db,"UPDATE entry_drafts SET used_at=CURRENT_TIMESTAMP WHERE id=? AND used_at IS NULL",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not consume entry ticket");
      sqlite3_bind_int(s,1,draft_id); bool consumed=sqlite3_step(s)==SQLITE_DONE && sqlite3_changes(db)==1; sqlite3_finalize(s); if(!consumed) return json_error(409,"entry ticket has already been used");
      if(sqlite3_prepare_v2(db,"UPDATE ocr_results SET used_at=CURRENT_TIMESTAMP WHERE id=? AND used_at IS NULL",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not consume OCR result");
      sqlite3_bind_int(s,1,ocr_result_id); bool ocr_consumed=sqlite3_step(s)==SQLITE_DONE && sqlite3_changes(db)==1; sqlite3_finalize(s); if(!ocr_consumed) return json_error(409,"OCR result has already been used");
      std::string normalized_mobile=normalize_indian_mobile(mobile);
      if(!mobile.empty()) {
        std::string message="MITS parking: "+name+", vehicle "+plate+", slot "+slot+". Entry recorded.";
        if(sqlite3_prepare_v2(db,"INSERT INTO sms_outbox(person_id,destination,body,status,last_error) VALUES(?,?,?,?,?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not queue SMS notification");
        sqlite3_bind_int(s,1,person_id); sqlite3_bind_text(s,2,normalized_mobile.empty()?mobile.c_str():normalized_mobile.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,3,message.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,4,normalized_mobile.empty()?"SKIPPED_INVALID_DESTINATION":"QUEUED",-1,SQLITE_STATIC); if(normalized_mobile.empty()) sqlite3_bind_text(s,5,"Invalid Indian mobile number",-1,SQLITE_STATIC); else sqlite3_bind_null(s,5); if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(500,"could not queue SMS notification"); } sqlite3_finalize(s);
      }
      tx.commit(); crow::json::wvalue out; out["status"]="ENTRY_RECORDED"; out["person_id"]=person_id; out["name"]=name; out["type"]=person_type; out["branch"]=branch; out["mode"]=mode; out["vehicle_number"]=plate; out["slot"]=slot; publish("entry"); return json_response(out,201);
    } catch(const std::exception&) { return json_error(500,"vehicle entry completion failed"); }
  });

  CROW_ROUTE(app,"/api/ocr/plate").methods("POST"_method)([](const crow::request& r){
    auto role=role_for(r); if(!allowed(role,"GATE")) return json_error(403,"gate access required");
    auto b=crow::json::load(r.body); if(!b || !b.has("entry_token") || !b.has("image_data")) return json_error(400,"entry_token and image_data required");
    std::string entry_token,image_data; try { entry_token=b["entry_token"].s(); image_data=b["image_data"].s(); } catch (...) { return json_error(400,"entry_token and image_data must be strings"); }
    if(entry_token.empty() || entry_token.size()>2048 || image_data.size()>2*1024*1024) return json_error(413,"invalid ticket or oversized image");
    bool png=image_data.rfind("data:image/png;base64,",0)==0;
    if(!png && image_data.rfind("data:image/jpeg;base64,",0)!=0 && image_data.rfind("data:image/jpg;base64,",0)!=0) return json_error(415,"send a JPEG or PNG data URL");
    auto bytes=decode_base64_image(image_data); if(bytes.empty() || bytes.size()>1500000) return json_error(400,"invalid or oversized image data");
    int draft_id=0;
    {
      std::lock_guard<std::mutex> lock(db_mutex); SqlTransaction tx; sqlite3_stmt* s=nullptr; std::string th=sha256(entry_token);
      if(sqlite3_prepare_v2(db,"SELECT id,ocr_attempts FROM entry_drafts WHERE token_hash=? AND used_at IS NULL AND expires_at>CURRENT_TIMESTAMP",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not validate entry ticket");
      sqlite3_bind_text(s,1,th.c_str(),-1,SQLITE_TRANSIENT);
      if(sqlite3_step(s)!=SQLITE_ROW) { sqlite3_finalize(s); return json_error(409,"entry ticket is invalid or expired"); }
      draft_id=sqlite3_column_int(s,0); int attempts=sqlite3_column_int(s,1); sqlite3_finalize(s);
      if(attempts>=3) return json_error(429,"maximum of three OCR attempts reached; entry is blocked");
      if(sqlite3_prepare_v2(db,"UPDATE entry_drafts SET ocr_attempts=ocr_attempts+1 WHERE id=? AND ocr_attempts<3 AND used_at IS NULL",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not count OCR attempt");
      sqlite3_bind_int(s,1,draft_id); bool incremented=sqlite3_step(s)==SQLITE_DONE && sqlite3_changes(db)==1; sqlite3_finalize(s); if(!incremented) return json_error(429,"maximum of three OCR attempts reached; entry is blocked");
      tx.commit();
    }
    std::string image_path="/tmp/mits-plate-"+random_hex(12)+(png?".png":".jpg");
    { std::ofstream image_file(image_path,std::ios::binary); if(!image_file) return json_error(500,"cannot create temporary OCR image"); image_file.write(reinterpret_cast<const char*>(bytes.data()),static_cast<std::streamsize>(bytes.size())); if(!image_file.good()) { image_file.close(); std::remove(image_path.c_str()); return json_error(500,"cannot save OCR image"); } }
    std::string command="tesseract "+image_path+" stdout --psm 7 -c tessedit_char_whitelist=ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 2>/dev/null";
    FILE* pipe=popen(command.c_str(),"r"); if(!pipe) { std::remove(image_path.c_str()); return json_error(503,"Tesseract OCR is not available on the server"); }
    std::string recognized; char buffer[128]; while(fgets(buffer,sizeof(buffer),pipe)) { recognized+=buffer; if(recognized.size()>128) break; }
    int process_status=pclose(pipe); std::remove(image_path.c_str());
    std::string plate=normalize_indian_plate(recognized);
    if (process_status != 0 && WIFEXITED(process_status) && WEXITSTATUS(process_status) == 127)
      return json_error(503, "Tesseract OCR is not installed or not on the server PATH");
    if(process_status!=0 || plate.empty()) { crow::json::wvalue out; out["valid"]=false; out["error"]="Plate could not be read confidently. Reframe and try again. Three attempts maximum."; return json_response(out,422); }
    std::string ocr_token=random_hex(32),ocr_hash=sha256(ocr_token);
    {
      std::lock_guard<std::mutex> lock(db_mutex); sqlite3_stmt* s=nullptr;
      if(sqlite3_prepare_v2(db,"INSERT INTO ocr_results(token_hash,draft_id,plate,expires_at) SELECT ?,id,?,expires_at FROM entry_drafts WHERE id=? AND used_at IS NULL AND expires_at>CURRENT_TIMESTAMP",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not save OCR result");
      sqlite3_bind_text(s,1,ocr_hash.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,2,plate.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_int(s,3,draft_id);
      bool saved=sqlite3_step(s)==SQLITE_DONE && sqlite3_changes(db)==1; sqlite3_finalize(s); if(!saved) return json_error(409,"entry ticket expired while OCR was running");
    }
    crow::json::wvalue out; out["valid"]=true; out["plate"]=plate; out["ocr_token"]=ocr_token; out["attempts_remaining"]=2; out["engine"]="Tesseract"; return json_response(out);
  });

  CROW_ROUTE(app,"/api/scan/entry/<string>").methods("POST"_method)([](const crow::request& r,std::string mode){
    auto role=role_for(r); if(!allowed(role,"GATE")) return json_error(403,"gate access required");
    if(mode!="CAR" && mode!="BIKE" && mode!="WALK") return json_error(400,"mode must be CAR, BIKE or WALK");
    if(mode=="CAR" || mode=="BIKE") return json_error(409,"vehicle entry requires the separate OCR ticket workflow: prepare, OCR, then complete");
    auto b=crow::json::load(r.body); if(!b || !b.has("qr_token")) return json_error(400,"qr_token required");
    std::string token; try { token=b["qr_token"].s(); } catch (...) { return json_error(400,"qr_token must be a string"); }
    if(token.empty() || token.size()>2048) return json_error(400,"invalid QR token");
    std::string plate;
    if(mode!="WALK") {
      if(!b.has("plate")) return json_error(400,"plate required for vehicle entry");
      try { plate=normalize_indian_plate(b["plate"].s()); } catch (...) { return json_error(400,"plate must be a string"); }
      if(plate.empty()) return json_error(400,"invalid Indian vehicle registration number");
    }
    std::lock_guard<std::mutex> lock(db_mutex);
    try {
      SqlTransaction tx; sqlite3_stmt* s=nullptr; std::string token_hash=sha256(token);
      const char* identity_sql="SELECT p.id,p.full_name,p.person_type,COALESCE(p.branch,''),COALESCE(p.mobile,'') FROM qr_credentials q JOIN people p ON p.id=q.person_id WHERE q.token_hash=? AND q.revoked=0 AND (q.expires_at IS NULL OR q.expires_at>CURRENT_TIMESTAMP) AND p.status='ACTIVE'";
      if(sqlite3_prepare_v2(db,identity_sql,-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not validate identity");
      sqlite3_bind_text(s,1,token_hash.c_str(),-1,SQLITE_TRANSIENT);
      if(sqlite3_step(s)!=SQLITE_ROW) { sqlite3_finalize(s); return json_error(401,"QR is invalid, expired or revoked"); }
      int person_id=sqlite3_column_int(s,0); std::string name=textcol(s,1),person_type=textcol(s,2),branch=textcol(s,3),mobile=textcol(s,4); sqlite3_finalize(s);
      if(mode=="WALK") {
        if(sqlite3_prepare_v2(db,"SELECT 1 FROM pedestrian_sessions WHERE person_id=? AND status='ACTIVE' UNION SELECT 1 FROM parking_sessions WHERE person_id=? AND status='ACTIVE' LIMIT 1",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not check active presence");
        sqlite3_bind_int(s,1,person_id); sqlite3_bind_int(s,2,person_id);
        bool active=sqlite3_step(s)==SQLITE_ROW; sqlite3_finalize(s); if(active) return json_error(409,"person already has an active campus session");
        if(sqlite3_prepare_v2(db,"INSERT INTO pedestrian_sessions(person_id) VALUES(?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not prepare walking entry");
        sqlite3_bind_int(s,1,person_id); if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(409,"walking entry could not be recorded"); } sqlite3_finalize(s);
      } else {
        if(sqlite3_prepare_v2(db,"SELECT 1 FROM pedestrian_sessions WHERE person_id=? AND status='ACTIVE' UNION SELECT 1 FROM parking_sessions WHERE person_id=? AND status='ACTIVE' LIMIT 1",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not check active presence");
        sqlite3_bind_int(s,1,person_id); sqlite3_bind_int(s,2,person_id);
        bool active=sqlite3_step(s)==SQLITE_ROW; sqlite3_finalize(s); if(active) return json_error(409,"person already has an active campus session");
        int vehicle_id=0;
        if(sqlite3_prepare_v2(db,"SELECT id,person_id FROM vehicles WHERE category=? AND plate=?",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not inspect vehicle");
        sqlite3_bind_text(s,1,mode.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,2,plate.c_str(),-1,SQLITE_TRANSIENT);
        if(sqlite3_step(s)==SQLITE_ROW) { vehicle_id=sqlite3_column_int(s,0); int owner=sqlite3_column_int(s,1); sqlite3_finalize(s); if(owner!=person_id) return json_error(409,"vehicle number is registered to another person"); }
        else { sqlite3_finalize(s); if(sqlite3_prepare_v2(db,"INSERT INTO vehicles(person_id,category,plate) VALUES(?,?,?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not prepare vehicle record"); sqlite3_bind_int(s,1,person_id); sqlite3_bind_text(s,2,mode.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,3,plate.c_str(),-1,SQLITE_TRANSIENT); if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(409,"vehicle could not be registered"); } vehicle_id=(int)sqlite3_last_insert_rowid(db); sqlite3_finalize(s); }
        if(sqlite3_prepare_v2(db,"SELECT 1 FROM parking_sessions WHERE vehicle_id=? AND status='ACTIVE' LIMIT 1",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not check vehicle session");
        sqlite3_bind_int(s,1,vehicle_id); bool vehicle_active=sqlite3_step(s)==SQLITE_ROW; sqlite3_finalize(s); if(vehicle_active) return json_error(409,"vehicle already has an active parking session");
        if(sqlite3_prepare_v2(db,"SELECT id FROM parking_slots WHERE category=? AND status='AVAILABLE' ORDER BY (SELECT COUNT(*) FROM parking_slots x WHERE x.zone=parking_slots.zone AND x.status='OCCUPIED'),zone,id LIMIT 1",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not allocate parking slot");
        sqlite3_bind_text(s,1,mode.c_str(),-1,SQLITE_TRANSIENT); if(sqlite3_step(s)!=SQLITE_ROW) { sqlite3_finalize(s); return json_error(409,"no available parking slots"); } std::string slot=textcol(s,0); sqlite3_finalize(s);
        if(sqlite3_prepare_v2(db,"UPDATE parking_slots SET status='OCCUPIED' WHERE id=? AND category=? AND status='AVAILABLE'",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not reserve parking slot");
        sqlite3_bind_text(s,1,slot.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,2,mode.c_str(),-1,SQLITE_TRANSIENT); bool reserved=sqlite3_step(s)==SQLITE_DONE && sqlite3_changes(db)==1; sqlite3_finalize(s); if(!reserved) return json_error(409,"parking slot was taken; retry the scan");
        if(sqlite3_prepare_v2(db,"INSERT INTO parking_sessions(person_id,vehicle_id,slot_id) VALUES(?,?,?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not create parking session");
        sqlite3_bind_int(s,1,person_id); sqlite3_bind_int(s,2,vehicle_id); sqlite3_bind_text(s,3,slot.c_str(),-1,SQLITE_TRANSIENT); if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(409,"parking session could not be created"); } sqlite3_finalize(s);
        std::string normalized_mobile=normalize_indian_mobile(mobile);
        if(!mobile.empty()) {
          std::string message="MITS parking: "+name+", vehicle "+plate+", slot "+slot+". Entry recorded.";
          if(sqlite3_prepare_v2(db,"INSERT INTO sms_outbox(person_id,destination,body,status,last_error) VALUES(?,?,?,?,?)",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not queue SMS notification");
          sqlite3_bind_int(s,1,person_id); sqlite3_bind_text(s,2,normalized_mobile.empty()?mobile.c_str():normalized_mobile.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,3,message.c_str(),-1,SQLITE_TRANSIENT); sqlite3_bind_text(s,4,normalized_mobile.empty()?"SKIPPED_INVALID_DESTINATION":"QUEUED",-1,SQLITE_STATIC); if(normalized_mobile.empty()) sqlite3_bind_text(s,5,"Invalid Indian mobile number",-1,SQLITE_STATIC); else sqlite3_bind_null(s,5); if(sqlite3_step(s)!=SQLITE_DONE) { sqlite3_finalize(s); return json_error(500,"could not queue SMS notification"); } sqlite3_finalize(s);
        }
        crow::json::wvalue out; out["person_id"]=person_id; out["vehicle_id"]=vehicle_id; out["name"]=name; out["type"]=person_type; out["branch"]=branch; out["mode"]=mode; out["slot"]=slot; out["status"]="ENTRY_RECORDED";
        tx.commit(); publish("entry"); return json_response(out,201);
      }
      crow::json::wvalue out; out["person_id"]=person_id; out["name"]=name; out["type"]=person_type; out["branch"]=branch; out["mode"]=mode; out["status"]="ENTRY_RECORDED";
      tx.commit(); publish("entry"); return json_response(out,201);
    } catch(const std::exception&) { return json_error(500,"entry transaction failed"); }
  });
  CROW_ROUTE(app,"/api/scan/exit/<string>").methods("POST"_method)([](const crow::request& r,std::string mode){
    auto role=role_for(r); if(!allowed(role,"GATE")) return json_error(403,"gate access required");
    if(mode!="CAR" && mode!="BIKE" && mode!="WALK") return json_error(400,"mode must be CAR, BIKE or WALK");
    auto b=crow::json::load(r.body); if(!b || !b.has("qr_token")) return json_error(400,"qr_token required");
    std::string token; try { token=b["qr_token"].s(); } catch (...) { return json_error(400,"qr_token must be a string"); }
    if(token.empty() || token.size()>2048) return json_error(400,"invalid QR token");
    std::lock_guard<std::mutex> lock(db_mutex);
    try {
      SqlTransaction tx; sqlite3_stmt* s=nullptr; std::string th=sha256(token);
      if(sqlite3_prepare_v2(db,"SELECT p.id FROM qr_credentials q JOIN people p ON p.id=q.person_id WHERE q.token_hash=? AND q.revoked=0 AND (q.expires_at IS NULL OR q.expires_at>CURRENT_TIMESTAMP) AND p.status='ACTIVE'",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not validate QR");
      sqlite3_bind_text(s,1,th.c_str(),-1,SQLITE_TRANSIENT); if(sqlite3_step(s)!=SQLITE_ROW) { sqlite3_finalize(s); return json_error(401,"QR is invalid, expired or revoked"); } int person_id=sqlite3_column_int(s,0); sqlite3_finalize(s);
      if(mode=="WALK") {
        if(sqlite3_prepare_v2(db,"SELECT id FROM pedestrian_sessions WHERE person_id=? AND status='ACTIVE' ORDER BY id DESC LIMIT 1",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not find walking session");
        sqlite3_bind_int(s,1,person_id); if(sqlite3_step(s)!=SQLITE_ROW) { sqlite3_finalize(s); return json_error(409,"no active walking session"); } int session_id=sqlite3_column_int(s,0); sqlite3_finalize(s);
        if(sqlite3_prepare_v2(db,"UPDATE pedestrian_sessions SET status='CLOSED',exit_at=CURRENT_TIMESTAMP WHERE id=? AND status='ACTIVE'",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not close walking session");
        sqlite3_bind_int(s,1,session_id); bool closed=sqlite3_step(s)==SQLITE_DONE && sqlite3_changes(db)==1; sqlite3_finalize(s); if(!closed) return json_error(409,"walking session was already closed");
      } else {
        if(sqlite3_prepare_v2(db,"SELECT ps.id,ps.slot_id FROM parking_sessions ps JOIN vehicles v ON v.id=ps.vehicle_id WHERE ps.person_id=? AND ps.status='ACTIVE' AND v.category=? ORDER BY ps.id DESC LIMIT 1",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not find parking session");
        sqlite3_bind_int(s,1,person_id); sqlite3_bind_text(s,2,mode.c_str(),-1,SQLITE_TRANSIENT); if(sqlite3_step(s)!=SQLITE_ROW) { sqlite3_finalize(s); return json_error(409,"no active vehicle session"); } int session_id=sqlite3_column_int(s,0); std::string slot=textcol(s,1); sqlite3_finalize(s);
        if(sqlite3_prepare_v2(db,"UPDATE parking_sessions SET status='CLOSED',exit_at=CURRENT_TIMESTAMP WHERE id=? AND status='ACTIVE'",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not close parking session"); sqlite3_bind_int(s,1,session_id); bool closed=sqlite3_step(s)==SQLITE_DONE && sqlite3_changes(db)==1; sqlite3_finalize(s); if(!closed) return json_error(409,"parking session was already closed");
        if(sqlite3_prepare_v2(db,"UPDATE parking_slots SET status='AVAILABLE' WHERE id=? AND status='OCCUPIED'",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not release slot"); sqlite3_bind_text(s,1,slot.c_str(),-1,SQLITE_TRANSIENT); bool released=sqlite3_step(s)==SQLITE_DONE && sqlite3_changes(db)==1; sqlite3_finalize(s); if(!released) return json_error(500,"parking slot state is inconsistent; contact an administrator");
      }
      tx.commit(); crow::json::wvalue out; out["status"]="EXIT_RECORDED"; out["person_id"]=person_id; publish("exit"); return json_response(out);
    } catch(const std::exception&) { return json_error(500,"exit transaction failed"); }
  });
  CROW_ROUTE(app,"/api/sms/status").methods("GET"_method)([](const crow::request& r){
    if(!sms_gateway_authorized(r)) return json_error(401,"SMS gateway authentication required");
    std::lock_guard<std::mutex> lock(db_mutex); sqlite3_stmt* s=nullptr;
    if(sqlite3_prepare_v2(db,"SELECT status,COUNT(*) FROM sms_outbox GROUP BY status",-1,&s,nullptr)!=SQLITE_OK) return json_error(500,"could not inspect SMS queue");
    crow::json::wvalue counts;
    while(sqlite3_step(s)==SQLITE_ROW) counts[textcol(s,0)]=sqlite3_column_int(s,1);
    sqlite3_finalize(s); crow::json::wvalue out; out["authorized"]=true; out["auto_send_enabled"]=(env("MITS_SMS_AUTOSEND_ENABLED","0")=="1"); out["counts"]=std::move(counts); return json_response(out);
  });
  // Android gateway atomically claims one valid SMS job.
  // A claim expires after 2 minutes. Every claim counts as one of 3 total attempts.
  CROW_ROUTE(app,"/api/sms/next").methods("GET"_method)([](const crow::request& r){
    if (!sms_gateway_authorized(r)) return json_error(401, "SMS gateway authentication required");
    if (env("MITS_SMS_AUTOSEND_ENABLED","0") != "1") return json_error(423,"automatic SMS dispatch is disabled by server configuration");
    std::lock_guard<std::mutex> lock(db_mutex);
    try {
      SqlTransaction tx;
      sqlite3_stmt* s = nullptr;

      // Recover abandoned claims. Each abandoned claim consumes an attempt.
      const char* recover =
        "UPDATE sms_outbox SET "
        "retry_count=retry_count+1,"
        "status='FAILED',"
        "last_error='Gateway claim expired; delivery is uncertain and requires manual review',claim_token=NULL,claimed_at=NULL "
        "WHERE status='SENDING' AND claimed_at IS NOT NULL "
        "AND claimed_at <= datetime('now','-2 minutes')";
      if (sqlite3_prepare_v2(db, recover, -1, &s, nullptr) != SQLITE_OK)
        return json_error(500, "could not recover expired SMS claims");
      if (sqlite3_step(s) != SQLITE_DONE) {
        sqlite3_finalize(s);
        return json_error(500, "could not recover expired SMS claims");
      }
      sqlite3_finalize(s);

      const char* pick =
        "SELECT id,destination,body FROM sms_outbox "
        "WHERE status='QUEUED' AND retry_count<3 ORDER BY id ASC LIMIT 1";
      if (sqlite3_prepare_v2(db, pick, -1, &s, nullptr) != SQLITE_OK)
        return json_error(500, "could not inspect SMS queue");

      if (sqlite3_step(s) != SQLITE_ROW) {
        sqlite3_finalize(s);
        tx.commit();
        crow::json::wvalue empty;
        empty["available"] = false;
        return json_response(empty);
      }

      int id = sqlite3_column_int(s, 0);
      std::string destination = textcol(s, 1), body = textcol(s, 2);
      sqlite3_finalize(s);

      // Revalidate legacy queue records independently of registration validation.
      std::string normalized_destination = normalize_indian_mobile(destination);
      if (normalized_destination.empty()) {
        if (sqlite3_prepare_v2(db,
            "UPDATE sms_outbox SET status='SKIPPED_INVALID_DESTINATION',"
            "last_error='Invalid Indian mobile number',claim_token=NULL,claimed_at=NULL WHERE id=?",
            -1, &s, nullptr) != SQLITE_OK)
          return json_error(500, "could not skip invalid SMS destination");
        sqlite3_bind_int(s, 1, id);
        if (sqlite3_step(s) != SQLITE_DONE) {
          sqlite3_finalize(s);
          return json_error(500, "could not skip invalid SMS destination");
        }
        sqlite3_finalize(s);
        tx.commit();
        crow::json::wvalue skipped;
        skipped["available"] = false;
        skipped["skipped_invalid_destination"] = true;
        return json_response(skipped);
      }

      std::string claim = random_hex(24);
      if (sqlite3_prepare_v2(db,
          "UPDATE sms_outbox SET status='SENDING',destination=?,"
          "retry_count=retry_count+1,claim_token=?,claimed_at=CURRENT_TIMESTAMP WHERE id=? AND status='QUEUED' AND retry_count<3",
          -1, &s, nullptr) != SQLITE_OK)
        return json_error(500, "could not prepare SMS claim");

      sqlite3_bind_text(s, 1, normalized_destination.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(s, 2, claim.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int(s, 3, id);
      bool ok = sqlite3_step(s) == SQLITE_DONE && sqlite3_changes(db) == 1;
      sqlite3_finalize(s);
      if (!ok) return json_error(409, "SMS job could not be claimed");

      tx.commit();
      crow::json::wvalue out;
      out["available"] = true;
      out["id"] = id;
      out["destination"] = normalized_destination;
      out["body"] = body;
      out["claim_token"] = claim;
      return json_response(out);
    } catch (const std::exception&) {
      return json_error(500, "SMS queue error");
    }
  });

  // Android reports the SmsManager SENT callback result. SENT means accepted by Android's
  // messaging service; it is not proof that the recipient received the SMS.
  CROW_ROUTE(app,"/api/sms/result").methods("POST"_method)([](const crow::request& r){
    if (!sms_gateway_authorized(r)) return json_error(401, "SMS gateway authentication required");
    auto b = crow::json::load(r.body);
    if (!b || !b.has("id") || !b.has("claim_token") || !b.has("status"))
      return json_error(400, "id, claim_token and status are required");
    int id = 0;
    try { id = b["id"].i(); } catch (...) { return json_error(400, "invalid id"); }
    std::string claim, status, error;
    try { claim = b["claim_token"].s(); status = b["status"].s(); if (b.has("error")) error = b["error"].s(); }
    catch (...) { return json_error(400, "invalid result fields"); }
    if (id <= 0 || claim.empty() || (status != "SENT" && status != "FAILED"))
      return json_error(400, "invalid SMS result");
    std::lock_guard<std::mutex> lock(db_mutex);
    sqlite3_stmt* s = nullptr;
    const char* sql = status == "SENT"
      ? "UPDATE sms_outbox SET status='SENT',sent_at=CURRENT_TIMESTAMP,last_error=NULL,claim_token=NULL,claimed_at=NULL WHERE id=? AND status='SENDING' AND claim_token=?"
      : "UPDATE sms_outbox SET status=CASE WHEN retry_count>=3 THEN 'FAILED' ELSE 'QUEUED' END,last_error=?,claim_token=NULL,claimed_at=NULL WHERE id=? AND status='SENDING' AND claim_token=?";
    if (sqlite3_prepare_v2(db, sql, -1, &s, nullptr) != SQLITE_OK) return json_error(500, "could not update SMS result");
    if (status == "SENT") {
      sqlite3_bind_int(s, 1, id); sqlite3_bind_text(s, 2, claim.c_str(), -1, SQLITE_TRANSIENT);
    } else {
      if (error.size() > 500) error.resize(500);
      sqlite3_bind_text(s, 1, error.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int(s, 2, id); sqlite3_bind_text(s, 3, claim.c_str(), -1, SQLITE_TRANSIENT);
    }
    bool ok = sqlite3_step(s) == SQLITE_DONE;
    int changed = sqlite3_changes(db); sqlite3_finalize(s);
    if (!ok) return json_error(500, "could not save SMS result");
    if (changed != 1) return json_error(409, "claim is invalid, expired or already processed");
    crow::json::wvalue out; out["updated"] = true; out["status"] = status;
    return json_response(out);
  });

  CROW_ROUTE(app,"/api/events").methods("GET"_method)([](const crow::request& r){
    if(role_for(r).empty())return crow::response(401);
    crow::response res;res.code=200;res.set_header("Content-Type","text/event-stream");res.set_header("Cache-Control","no-cache");res.set_header("Connection","keep-alive");
    std::string body="retry: 3000\n";{std::lock_guard<std::mutex> l(event_mutex);for(auto&e:sse_events)body+="data: "+e+"\n\n";}body+=": connected\n\n";res.body=body;return res;
  });
  CROW_ROUTE(app,"/").methods("GET"_method)([]{std::ifstream f(std::string(MITS_WEB_DIR)+"/index.html");std::stringstream b;b<<f.rdbuf();crow::response r(b.str());r.set_header("Content-Type","text/html");return r;});
  CROW_ROUTE(app,"/<path>").methods("GET"_method)([](const crow::request&,std::string path){if(path.find("..")!=std::string::npos)return crow::response(400);std::ifstream f(std::string(MITS_WEB_DIR)+"/"+path,std::ios::binary);if(!f)return crow::response(404);std::stringstream b;b<<f.rdbuf();crow::response r(b.str());if(path.size()>4&&path.substr(path.size()-4)==".css")r.set_header("Content-Type","text/css");else if(path.size()>3&&path.substr(path.size()-3)==".js")r.set_header("Content-Type","application/javascript");else if(path.size()>5&&path.substr(path.size()-5)==".html")r.set_header("Content-Type","text/html");return r;});
  int port=std::stoi(env("MITS_PORT","18080"));std::string bind=env("MITS_BIND","0.0.0.0");
  std::cout<<"MITS server listening on http://"<<bind<<":"<<port<<"\n";app.bindaddr(bind).port(port).multithreaded().run();
 } catch(const std::exception& e){std::cerr<<"Fatal: "<<e.what()<<"\n";return 1;}
 return 0;
}