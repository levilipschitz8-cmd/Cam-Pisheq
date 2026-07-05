// ================================================================
// ESP32-CAM - AICA EDITION v3 (cloud-controlled + OTA)
//
// YOUR SETUP, ALL BAKED IN:
//   Own network:   Aic  (pw: Aic@12344321)  -> http://192.168.4.1
//   Joins:         Cottages / Esp32Test / ABSolutely Connected
//   Name access:   http://aica.local  (on joined networks)
//   Stream login:  Mango / Pineapple Vape@1234
//
// FEATURES:
//   - Live control panel (resolution, quality, brightness,
//     contrast, saturation, exposure, flash, mirror, flip)
//   - Settings SAVED on the camera - survive reboots
//   - pisheqsys: self-registers by MAC + heartbeats every minute
//     (paste your API key below to activate)
//
// TO DO BEFORE FLASHING: paste API key in section 4.
// ================================================================

#include "esp_camera.h"
#include <WiFi.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <HTTPUpdate.h>
#include "esp_http_server.h"
#include "mbedtls/base64.h"

#define FIRMWARE_VERSION "3.0"

WiFiMulti wifiMulti;
Preferences prefs;

// ---------- 1. THE CAMERA'S OWN NETWORK ---------------------------
const char* ap_ssid     = "Aic";
const char* ap_password = "Aic@12344321";
// ------------------------------------------------------------------

// ---------- 2. NETWORKS THE CAMERA ALSO JOINS ---------------------
void addKnownNetworks() {
  wifiMulti.addAP("Cottages",             "C0ttage@37");
  wifiMulti.addAP("Esp32Test",            "12345678");
  wifiMulti.addAP("ABSolutely Connected", "Wifi@613");
}
// ------------------------------------------------------------------

// ---------- 3. NAME + STREAM LOGIN ---------------------------------
const char* mdns_name    = "aica";          // -> http://aica.local
const char* www_username = "Mango";
const char* www_password = "Pineapple Vape@1234";
// ------------------------------------------------------------------

// ---------- 4. PISHEQSYS -------------------------------------------
const char* API_URL = "https://cofrgojpwdyzfhfqnlch.supabase.co/functions/v1";
const char* API_KEY = "f1310b1dd101a666764fa0cbab676d16a40db83d3fccc142";
// (leave as-is to run standalone; camera works fine without it)
// ------------------------------------------------------------------

// ---------- AI Thinker ESP32-CAM pins (do not change) --------------
#define PWDN_GPIO_NUM 32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 0
#define SIOD_GPIO_NUM 26
#define SIOC_GPIO_NUM 27
#define Y9_GPIO_NUM 35
#define Y8_GPIO_NUM 34
#define Y7_GPIO_NUM 39
#define Y6_GPIO_NUM 36
#define Y5_GPIO_NUM 21
#define Y4_GPIO_NUM 19
#define Y3_GPIO_NUM 18
#define Y2_GPIO_NUM 5
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM 23
#define PCLK_GPIO_NUM 22
#define FLASH_LED_PIN 4
// ------------------------------------------------------------------

#define PART_BOUNDARY "123456789000000000000987654321"
static const char* STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char* STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char* STREAM_PART = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

httpd_handle_t stream_httpd = NULL;
bool flash_on = false;

// ---------- saved camera settings ----------
struct CamSettings {
  int settings_version = 0;   // tracks cloud config version
  int framesize  = 8;   // VGA
  int quality    = 12;
  int brightness = 0;
  int contrast   = 0;
  int saturation = 0;
  int hmirror    = 0;
  int vflip      = 0;
} cs;

void saveSettings() {
  prefs.begin("cam", false);
  prefs.putInt("ver", cs.settings_version);
  prefs.putInt("fs", cs.framesize);
  prefs.putInt("q",  cs.quality);
  prefs.putInt("br", cs.brightness);
  prefs.putInt("co", cs.contrast);
  prefs.putInt("sa", cs.saturation);
  prefs.putInt("hm", cs.hmirror);
  prefs.putInt("vf", cs.vflip);
  prefs.end();
}

void loadSettings() {
  prefs.begin("cam", true);
  cs.settings_version = prefs.getInt("ver", 0);
  cs.framesize  = prefs.getInt("fs", 8);
  cs.quality    = prefs.getInt("q", 12);
  cs.brightness = prefs.getInt("br", 0);
  cs.contrast   = prefs.getInt("co", 0);
  cs.saturation = prefs.getInt("sa", 0);
  cs.hmirror    = prefs.getInt("hm", 0);
  cs.vflip      = prefs.getInt("vf", 0);
  prefs.end();
}

void applySettings() {
  sensor_t *s = esp_camera_sensor_get();
  if (!s) return;
  s->set_framesize(s, (framesize_t)cs.framesize);
  s->set_quality(s, cs.quality);
  s->set_brightness(s, cs.brightness);
  s->set_contrast(s, cs.contrast);
  s->set_saturation(s, cs.saturation);
  s->set_hmirror(s, cs.hmirror);
  s->set_vflip(s, cs.vflip);
}

// ---------- Login check ----------
static bool check_auth(httpd_req_t *req) {
  char auth_header[128] = {0};
  size_t len = httpd_req_get_hdr_value_len(req, "Authorization");
  if (len > 0 && len < sizeof(auth_header)) {
    httpd_req_get_hdr_value_str(req, "Authorization", auth_header, sizeof(auth_header));
    char credentials[96];
    snprintf(credentials, sizeof(credentials), "%s:%s", www_username, www_password);
    unsigned char encoded[128];
    size_t encoded_len = 0;
    mbedtls_base64_encode(encoded, sizeof(encoded), &encoded_len,
                          (const unsigned char*)credentials, strlen(credentials));
    char expected[160];
    snprintf(expected, sizeof(expected), "Basic %.*s", (int)encoded_len, encoded);
    if (strcmp(auth_header, expected) == 0) return true;
  }
  httpd_resp_set_status(req, "401 Unauthorized");
  httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"ESP32-CAM\"");
  httpd_resp_send(req, "Login required", HTTPD_RESP_USE_STRLEN);
  return false;
}

// ---------- helper: read one query parameter ----------
static bool get_param(httpd_req_t *req, const char* name, char* out, size_t out_len) {
  char query[128];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) return false;
  return httpd_query_key_value(query, name, out, out_len) == ESP_OK;
}

// ---------- /control : live + remembered settings ----------
static esp_err_t control_handler(httpd_req_t *req) {
  if (!check_auth(req)) return ESP_OK;

  char var[24] = {0}, val[16] = {0};
  if (!get_param(req, "var", var, sizeof(var)) ||
      !get_param(req, "val", val, sizeof(val))) {
    httpd_resp_send(req, "missing var/val", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  int v = atoi(val);
  sensor_t *s = esp_camera_sensor_get();
  int res = 0;
  bool save = true;

  if      (!strcmp(var, "framesize"))  { res = s->set_framesize(s, (framesize_t)v); cs.framesize = v; }
  else if (!strcmp(var, "quality"))    { res = s->set_quality(s, v);    cs.quality = v; }
  else if (!strcmp(var, "brightness")) { res = s->set_brightness(s, v); cs.brightness = v; }
  else if (!strcmp(var, "contrast"))   { res = s->set_contrast(s, v);   cs.contrast = v; }
  else if (!strcmp(var, "saturation")) { res = s->set_saturation(s, v); cs.saturation = v; }
  else if (!strcmp(var, "hmirror"))    { res = s->set_hmirror(s, v);    cs.hmirror = v; }
  else if (!strcmp(var, "vflip"))      { res = s->set_vflip(s, v);      cs.vflip = v; }
  else if (!strcmp(var, "awb"))        { res = s->set_whitebal(s, v);      save = false; }
  else if (!strcmp(var, "aec"))        { res = s->set_exposure_ctrl(s, v); save = false; }
  else if (!strcmp(var, "aec_value"))  { res = s->set_aec_value(s, v);     save = false; }
  else if (!strcmp(var, "agc"))        { res = s->set_gain_ctrl(s, v);     save = false; }
  else if (!strcmp(var, "flash")) {
    flash_on = (v != 0);
    digitalWrite(FLASH_LED_PIN, flash_on ? HIGH : LOW);
    save = false;
  }
  else {
    httpd_resp_send(req, "unknown var", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  if (save) { cs.settings_version++; saveSettings(); }
  Serial.printf("[CONTROL] %s = %d (%s)\n", var, v, res == 0 ? "ok" : "failed");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_send(req, res == 0 ? "ok" : "failed", HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

// ---------- The MJPEG stream ----------
static esp_err_t stream_handler(httpd_req_t *req) {
  Serial.println(">>> Client opening stream...");
  if (!check_auth(req)) return ESP_OK;
  Serial.println(">>> Client connected! Streaming.");

  camera_fb_t *fb = NULL;
  esp_err_t res = ESP_OK;
  char part_buf[64];

  res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  if (res != ESP_OK) return res;

  while (true) {
    fb = esp_camera_fb_get();
    if (!fb) {
      Serial.println("Camera capture failed");
      res = ESP_FAIL;
    } else if (fb->format != PIXFORMAT_JPEG) {
      esp_camera_fb_return(fb);
      res = ESP_FAIL;
    }
    if (res == ESP_OK) {
      size_t hlen = snprintf(part_buf, 64, STREAM_PART, fb->len);
      res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
      if (res == ESP_OK) res = httpd_resp_send_chunk(req, part_buf, hlen);
      if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);
    }
    if (fb) { esp_camera_fb_return(fb); fb = NULL; }
    if (res != ESP_OK) break;
  }
  Serial.println(">>> Client disconnected.");
  return res;
}

// ---------- Homepage: modern UI, current values injected ----------
static esp_err_t index_handler(httpd_req_t *req) {
  if (!check_auth(req)) return ESP_OK;

  char page[6500];
  snprintf(page, sizeof(page), R"HTML(
<!DOCTYPE html><html><head>
<meta name='viewport' content='width=device-width, initial-scale=1'>
<title>Aica Camera</title>
<style>
 :root{--bg:#0f1115;--card:#1a1e26;--txt:#e8eaed;--mut:#8a919e;--acc:#4f8cff}
 *{box-sizing:border-box}
 body{margin:0;background:var(--bg);color:var(--txt);
      font-family:-apple-system,'Segoe UI',Roboto,sans-serif}
 .wrap{max-width:680px;margin:0 auto;padding:14px}
 h1{font-size:18px;font-weight:600;margin:6px 0 12px;display:flex;
    align-items:center;gap:8px}
 .dot{width:9px;height:9px;border-radius:50%%;background:#34c759;
      display:inline-block}
 .video{background:#000;border-radius:14px;overflow:hidden;
        box-shadow:0 8px 30px rgba(0,0,0,.5)}
 .video img{width:100%%;display:block}
 .card{background:var(--card);border-radius:14px;padding:16px;margin-top:14px}
 .card h3{margin:0 0 10px;font-size:13px;color:var(--mut);
          text-transform:uppercase;letter-spacing:.6px}
 .row{display:flex;align-items:center;gap:12px;margin:10px 0}
 .row label{flex:0 0 96px;font-size:14px}
 .row .val{flex:0 0 30px;text-align:right;font-size:13px;color:var(--acc)}
 input[type=range]{flex:1;accent-color:var(--acc);height:4px}
 select{flex:1;background:#252a35;color:var(--txt);border:1px solid #333a48;
        border-radius:8px;padding:8px;font-size:14px}
 .btns{display:flex;flex-wrap:wrap;gap:8px;margin-top:4px}
 .btn{flex:1;min-width:100px;background:#252a35;color:var(--txt);
      border:1px solid #333a48;border-radius:10px;padding:10px 8px;
      font-size:14px;cursor:pointer;transition:.15s}
 .btn.on{background:var(--acc);border-color:var(--acc);color:#fff}
 .hint{font-size:12px;color:var(--mut);margin-top:10px;line-height:1.5}
</style></head><body><div class='wrap'>
<h1><span class='dot'></span> Aica - Live Camera</h1>
<div class='video'><img src='/stream'></div>

<div class='card'><h3>Screen size</h3>
 <div class='row'><select onchange="ctl('framesize',this.value)">
  <option value='5' %s>QVGA 320x240 - fastest</option>
  <option value='8' %s>VGA 640x480 - balanced</option>
  <option value='9' %s>SVGA 800x600 - clear</option>
  <option value='10' %s>XGA 1024x768 - clearest</option>
 </select></div></div>

<div class='card'><h3>Picture</h3>
 <div class='row'><label>Quality</label>
  <input type='range' min='10' max='40' value='%d'
   oninput='sv(this)' onchange="ctl('quality',this.value)"><span class='val'>%d</span></div>
 <div class='row'><label>Brightness</label>
  <input type='range' min='-2' max='2' value='%d'
   oninput='sv(this)' onchange="ctl('brightness',this.value)"><span class='val'>%d</span></div>
 <div class='row'><label>Contrast</label>
  <input type='range' min='-2' max='2' value='%d'
   oninput='sv(this)' onchange="ctl('contrast',this.value)"><span class='val'>%d</span></div>
 <div class='row'><label>Saturation</label>
  <input type='range' min='-2' max='2' value='%d'
   oninput='sv(this)' onchange="ctl('saturation',this.value)"><span class='val'>%d</span></div>
 <div class='row'><label>Exposure</label>
  <input type='range' min='0' max='1200' value='300'
   oninput='sv(this)' onchange="ctl('aec',0);ctl('aec_value',this.value)"><span class='val'>auto</span></div>
</div>

<div class='card'><h3>Tools</h3>
 <div class='btns'>
  <button class='btn' onclick='tog(this,"flash")'>Flash light</button>
  <button class='btn %s' onclick='tog(this,"hmirror")'>Mirror</button>
  <button class='btn %s' onclick='tog(this,"vflip")'>Flip</button>
  <button class='btn' onclick='ctl("awb",1);ctl("aec",1);ctl("agc",1)'>Auto reset</button>
 </div>
 <p class='hint'>Lower quality number = sharper. Higher screen size = clearer
 but slower. Settings are saved on the camera and survive restarts.</p></div>
</div>
<script>
function ctl(v,val){fetch('/control?var='+v+'&val='+val)}
function sv(el){el.nextElementSibling.textContent=el.value}
function tog(b,v){b.classList.toggle('on');ctl(v,b.classList.contains('on')?1:0)}
</script></body></html>
)HTML",
    cs.framesize==5?"selected":"", cs.framesize==8?"selected":"",
    cs.framesize==9?"selected":"", cs.framesize==10?"selected":"",
    cs.quality, cs.quality,
    cs.brightness, cs.brightness,
    cs.contrast, cs.contrast,
    cs.saturation, cs.saturation,
    cs.hmirror?"on":"", cs.vflip?"on":"");

  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

void startCameraServer() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.max_uri_handlers = 8;
  httpd_uri_t index_uri   = { .uri="/",        .method=HTTP_GET, .handler=index_handler,   .user_ctx=NULL };
  httpd_uri_t stream_uri  = { .uri="/stream",  .method=HTTP_GET, .handler=stream_handler,  .user_ctx=NULL };
  httpd_uri_t control_uri = { .uri="/control", .method=HTTP_GET, .handler=control_handler, .user_ctx=NULL };
  if (httpd_start(&stream_httpd, &config) == ESP_OK) {
    httpd_register_uri_handler(stream_httpd, &index_uri);
    httpd_register_uri_handler(stream_httpd, &stream_uri);
    httpd_register_uri_handler(stream_httpd, &control_uri);
  }
}

// ---------- pisheqsys: two-way sync + OTA ----------
// Sends status, reads back desired settings + firmware instructions.
String apiPostGetBody(const char* path, const String& body) {
  if (strncmp(API_KEY, "PASTE_", 6) == 0 || strlen(API_KEY) == 0) return "";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.begin(client, String(API_URL) + path);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Api-Key", API_KEY);
  int code = http.POST(body);
  String resp = (code > 0) ? http.getString() : "";
  if (code == 200) Serial.printf("[API] POST %s -> 200 OK\n", path);
  else Serial.printf("[API] POST %s -> %d %s\n", path, code,
                     resp.length() ? resp.c_str() : "(connection failed)");
  http.end();
  return (code == 200) ? resp : "";
}

void doOtaUpdate(const char* url, const char* version) {
  Serial.printf("[OTA] New firmware %s available. Downloading...\n", version);
  Serial.println("[OTA] Camera will reboot itself when done. Do not unplug!");
  WiFiClientSecure client;
  client.setInsecure();
  httpUpdate.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);  // GitHub URLs redirect
  httpUpdate.rebootOnUpdate(true);
  t_httpUpdate_return ret = httpUpdate.update(client, url);
  if (ret == HTTP_UPDATE_FAILED)
    Serial.printf("[OTA] FAILED: %s\n", httpUpdate.getLastErrorString().c_str());
  // on success the camera reboots into the new firmware automatically
}

void handleApiResponse(const String& resp) {
  if (resp.length() == 0) return;
  JsonDocument doc;
  if (deserializeJson(doc, resp)) return;   // not JSON / parse error

  // --- remote settings ---
  int cloudVer = doc["settings_version"] | -1;
  if (cloudVer > cs.settings_version && doc["desired_settings"].is<JsonObject>()) {
    JsonObject d = doc["desired_settings"];
    cs.framesize  = d["framesize"]  | cs.framesize;
    cs.quality    = d["quality"]    | cs.quality;
    cs.brightness = d["brightness"] | cs.brightness;
    cs.contrast   = d["contrast"]   | cs.contrast;
    cs.saturation = d["saturation"] | cs.saturation;
    cs.hmirror    = d["hmirror"]    | cs.hmirror;
    cs.vflip      = d["vflip"]      | cs.vflip;
    cs.settings_version = cloudVer;
    applySettings();
    saveSettings();
    Serial.printf("[SYNC] Applied settings v%d from pisheqsys\n", cloudVer);
  }

  // --- OTA firmware ---
  if (doc["firmware"].is<JsonObject>()) {
    const char* url = doc["firmware"]["url"] | "";
    const char* ver = doc["firmware"]["version"] | "";
    if (strlen(url) > 0) doOtaUpdate(url, ver);
  }
}

String statusBody() {
  return String("{\"mac_address\":\"") + WiFi.macAddress() +
         "\",\"ip\":\"" + WiFi.localIP().toString() +
         "\",\"rssi\":" + String(WiFi.RSSI()) +
         ",\"firmware_version\":\"" FIRMWARE_VERSION "\"" +
         ",\"settings_version\":" + String(cs.settings_version) + "}";
}

void apiRegister()  { handleApiResponse(apiPostGetBody("/camera-register",  statusBody())); }
void apiHeartbeat() { handleApiResponse(apiPostGetBody("/camera-heartbeat", statusBody())); }

void setup() {
  Serial.begin(115200);
  Serial.println();
  Serial.println("AICA EDITION v" FIRMWARE_VERSION " starting...");

  pinMode(FLASH_LED_PIN, OUTPUT);
  digitalWrite(FLASH_LED_PIN, LOW);

  loadSettings();

  // ---------- Camera ----------
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk  = XCLK_GPIO_NUM;   config.pin_pclk  = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;  config.pin_href  = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM; config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn  = PWDN_GPIO_NUM;   config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;

  if (psramFound()) {
    config.frame_size   = (framesize_t)cs.framesize;
    config.jpeg_quality = cs.quality;
    config.fb_count     = 2;
  } else {
    config.frame_size   = FRAMESIZE_QVGA;
    config.jpeg_quality = 15;
    config.fb_count     = 1;
  }

  if (esp_camera_init(&config) != ESP_OK) {
    Serial.println("Camera init failed - check ribbon cable, press RST.");
    return;
  }
  applySettings();
  Serial.println("Camera OK (saved settings applied)");

  // ---------- Dual WiFi ----------
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(ap_ssid, ap_password);
  WiFi.setSleep(false);

  addKnownNetworks();
  Serial.println("Own network 'Aic' UP. Searching for known WiFi (10s)...");
  unsigned long start = millis();
  while (wifiMulti.run() != WL_CONNECTED && millis() - start < 10000) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (MDNS.begin(mdns_name)) MDNS.addService("http", "tcp", 80);

  startCameraServer();

  Serial.print("Camera ID (MAC): ");
  Serial.println(WiFi.macAddress());   // <-- needed for the worker + pisheqsys

  if (WiFi.status() == WL_CONNECTED) apiRegister();

  Serial.println("=================================================");
  Serial.printf ("  WAY 1: join WiFi 'Aic' -> http://192.168.4.1\n");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("  WAY 2: on '%s' -> http://%s or http://aica.local\n",
                  WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  }
  Serial.println("  Login: Mango / your stream password");
  Serial.println("=================================================");
}

unsigned long lastBeat = 0;
unsigned long lastApiBeat = 0;
bool wasConnected = false;

void loop() {
  unsigned long now = millis();

  if (now - lastBeat > 10000) {
    lastBeat = now;
    bool conn = (wifiMulti.run() == WL_CONNECTED);
    Serial.printf("[STATUS] Own net 'Aic': %d device(s) | ",
                  WiFi.softAPgetStationNum());
    if (conn) {
      Serial.printf("Joined '%s' at http://%s (%d dBm)\n",
                    WiFi.SSID().c_str(),
                    WiFi.localIP().toString().c_str(), WiFi.RSSI());
      if (!wasConnected) apiRegister();   // re-register after reconnect
    } else {
      Serial.println("No known WiFi in range (own network still works)");
    }
    wasConnected = conn;
  }

  if (now - lastApiBeat > 60000) {
    lastApiBeat = now;
    if (WiFi.status() == WL_CONNECTED) apiHeartbeat();
  }

  delay(100);
}
