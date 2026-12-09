#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <Preferences.h>
#include <Wire.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"


const int BUTTON_PIN = 33;
const int SDA_PIN = 21, SCL_PIN = 22;
const uint8_t ADS_ADDR = 0x48;
const float SHUNT_OHMS = 200.0f; // Verify actual shunt before use.
const float PGA_FS[] = {6.144f, 4.096f, 2.048f, 1.024f, 0.512f, 0.256f};
int PGA = 5;
uint32_t droppedSamples = 0;
const int SAMPLE_RATE = 50;
const uint32_t PERIOD_MS = 1000 / SAMPLE_RATE;
const int HISTORY_SIZE = 60;  // 60 one-second results
const int QUEUE_SIZE = 600;   // ~10 minutes of averaged results
const int MAX_CAL = 32;

const char* AP_SSID = "ESP32_CurrentMeter";
const char* AP_PASS = "12345678"; // Change before public use.
IPAddress apIP(192, 168, 4, 1);
IPAddress subnet(255, 255, 255, 0);
const char* SERVER_PATH = "/measurement";

struct NetworkConfig {
  uint32_t version;
  char ssid[33];
  char password[64];
  char ip[16];
  uint16_t port;
};

struct Calibration {
  uint32_t version;
  uint32_t count;
  float measured[MAX_CAL];
  float reference[MAX_CAL];
};

struct Sample {
  uint32_t time_ms;
  float current_uA;
};

struct Reading {
  uint32_t time_ms;
  float raw_uA;
  float current_uA;
  uint8_t validRaw;
  uint8_t validCal;
};

bool validNetwork(const NetworkConfig& c);
bool validCalibration(const Calibration& c);
float calibrate(float x, const Calibration& c);
bool parseCalibration(String input, Calibration& c);

NetworkConfig network = {};
Calibration calibration = {};
uint32_t calGeneration = 0;
bool apMode = false, nvsOK = false, networkReady = false;
bool webReady = false;
String serverURL;
Preferences prefs;
WebServer server(80);
QueueHandle_t sampleQueue = nullptr;
SemaphoreHandle_t dataMutex = nullptr;
Reading history[HISTORY_SIZE];
int sampleCount = 0, writeIndex = 0;


bool validIP(const String& s) {
  int parts = 0, digits = 0, value = 0;
  for (unsigned int i = 0; i < s.length(); ++i) {
    char c = s[i];
    if (c >= '0' && c <= '9') {
      if (++digits > 3) return false;
      value = value * 10 + c - '0';
      if (value > 255) return false;
    } else if (c == '.' && digits > 0) {
      ++parts; digits = 0; value = 0;
    } else return false;
  }
  if (parts != 3 || digits == 0) return false;
  IPAddress ip;
  return ip.fromString(s) && ip[0] != 0 && ip[0] < 224 &&
         ip[0] != 127;
}

bool validNetwork(const NetworkConfig& c) {
  if (c.version != 1 || c.port == 0 ||
      !memchr(c.ssid, 0, sizeof(c.ssid)) ||
      !memchr(c.password, 0, sizeof(c.password)) ||
      !memchr(c.ip, 0, sizeof(c.ip))) return false;
  size_t n = strlen(c.password);
  return c.ssid[0] && (n == 0 || (n >= 8 && n <= 63)) &&
         validIP(String(c.ip));
}

bool validCalibration(const Calibration& c) {
  if (c.version != 1 || c.count > MAX_CAL || c.count == 1) return false;
  for (uint32_t i = 0; i < c.count; ++i) {
    if (!isfinite(c.measured[i]) || !isfinite(c.reference[i]) ||
        c.measured[i] < 0 || c.reference[i] < 0) return false;
    if (i && (c.measured[i] <= c.measured[i-1] ||
              c.reference[i] < c.reference[i-1])) return false;
  }
  return true;
}

void loadSettings() {
  calibration.version = 1; 
  network.version = 1;
  network.port = 5000;
  strcpy(network.ip, "192.168.0.250");
  nvsOK = prefs.begin("currentmeter", false);
  if (!nvsOK) {
    Serial.println("NVS open failed");
    return;
  }
  NetworkConfig n = {};
  if (prefs.getBytesLength("net_v1") == sizeof(n) &&
      prefs.getBytes("net_v1", &n, sizeof(n)) == sizeof(n) &&
      validNetwork(n)) {
    network = n;
    networkReady = true;
  }
  Calibration c = {};
  if (prefs.getBytesLength("cal_v1") == sizeof(c) &&
      prefs.getBytes("cal_v1", &c, sizeof(c)) == sizeof(c) &&
      validCalibration(c)) calibration = c;
}

// No imaginary calibration, and no extrapolation outside measured range.
float calibrate(float x, const Calibration& c) {
  if (!isfinite(x)) return NAN;
  if (c.count == 0) return x; // explicitly reported as uncalibrated
  if (x < c.measured[0] || x > c.measured[c.count - 1]) return NAN;
  for (uint32_t i = 0; i + 1 < c.count; ++i) {
    if (x <= c.measured[i + 1]) {
      double ratio = (double(x) - c.measured[i]) /
                     (double(c.measured[i+1]) - c.measured[i]);
      return float(c.reference[i] +
                   ratio * (double(c.reference[i+1]) - c.reference[i]));
    }
  }
  return NAN;
}


bool writeReg(uint8_t reg, uint16_t value) {
  Wire.beginTransmission(ADS_ADDR);
  Wire.write(reg);
  Wire.write(uint8_t(value >> 8));
  Wire.write(uint8_t(value & 0xFF));
  return Wire.endTransmission() == 0;
}

bool readReg(uint8_t reg, uint16_t& value) {
  Wire.beginTransmission(ADS_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)ADS_ADDR, (uint8_t)2) != 2) return false;
  if (Wire.available() < 2) return false;
  uint8_t hi = Wire.read(), lo = Wire.read();
  value = (uint16_t(hi) << 8) | lo;
  return true;
}

bool readADS(int pga, int16_t& result) {
  uint16_t config = 0x8000 | (0b000 << 12) | (uint16_t(pga) << 9) |
                    (1 << 8) | (0b101 << 5) | 0x0003; // 250 SPS
  if (!writeReg(0x01, config)) return false;
  uint32_t start = millis();
  uint16_t value;
  do {
    if (!readReg(0x01, value)) return false;
    if (value & 0x8000) {
      if (!readReg(0x00, value)) return false;
      result = int16_t(value);
      return true;
    }
    delay(1);
  } while (millis() - start < 12);
  return false;
}

bool checkADS() {
  Wire.beginTransmission(ADS_ADDR);
  return Wire.endTransmission() == 0;
}

float measureCurrent() {
  int pgaUsed = PGA;
  int16_t raw;
  if (!readADS(pgaUsed, raw)) return NAN;
  int magnitude = abs(int(raw));
  if (magnitude > 30000 && PGA > 0) --PGA;
  else if (magnitude < 4000 && PGA < 5) ++PGA;
  // Never use a clipped conversion as a valid current value.
  if (raw == 32767 || raw == -32768) return NAN;
  float voltage = raw * PGA_FS[pgaUsed] / 32768.0f;
  // Retain the original sketch's absolute-current convention.
  return fabsf(voltage) / SHUNT_OHMS * 1000000.0f;
}


void measurementTask(void* parameter) {
  TickType_t next = xTaskGetTickCount();
  const TickType_t period = pdMS_TO_TICKS(PERIOD_MS);
  for (;;) {
    Calibration local;
    uint32_t generation;
    xSemaphoreTake(dataMutex, portMAX_DELAY);
    local = calibration;
    generation = calGeneration;
    xSemaphoreGive(dataMutex);

    double rawSum = 0, calSum = 0;
    int validRaw = 0, validCal = 0;
    bool timingOK = true;
    for (int k = 0; k < SAMPLE_RATE; ++k) {
      vTaskDelayUntil(&next, period);
      TickType_t now = xTaskGetTickCount();
      if (now - next >= period) {
        // Missed slot: never catch up with a burst of fake 50 Hz samples.
        next = now;
        timingOK = false;
        break;
      }
      float raw = measureCurrent();
      if (isfinite(raw)) {
        rawSum += raw;
        ++validRaw;
        float corrected = calibrate(raw, local);
        if (isfinite(corrected)) {
          calSum += corrected;
          ++validCal;
        }
      }
    }
    if (!timingOK) {
      Serial.println("Missed sample slot; restarting averaging window");
      continue;
    }
    Reading r = {};
    r.time_ms = millis();
    r.validRaw = validRaw;
    r.validCal = validCal;
    r.raw_uA = validRaw == SAMPLE_RATE ? float(rawSum / SAMPLE_RATE) : NAN;
    r.current_uA = validCal == SAMPLE_RATE ? float(calSum / SAMPLE_RATE) : NAN;

    xSemaphoreTake(dataMutex, portMAX_DELAY);
    bool sameCalibration = generation == calGeneration;
    if (sameCalibration && apMode) {
      history[writeIndex] = r;
      writeIndex = (writeIndex + 1) % HISTORY_SIZE;
      if (sampleCount < HISTORY_SIZE) ++sampleCount;
    }
    xSemaphoreGive(dataMutex);

    if (!sameCalibration) continue;
    if (!isfinite(r.current_uA)) {
      Serial.printf("Invalid window: raw=%d/50 corrected=%d/50\n", validRaw, validCal);
      continue;
    }
    if (!apMode && sampleQueue) {
      Sample s;
      s.time_ms = r.time_ms;
      s.current_uA = r.current_uA;
      if (xQueueSend(sampleQueue, &s, 0) != pdTRUE) {
        ++droppedSamples;
        Serial.printf("Queue full: dropped averages=%lu\n", (unsigned long)droppedSamples);
      }
    }
    Serial.printf("Average: raw=%.6f uA, output=%.6f uA\n", r.raw_uA, r.current_uA);
  }
}


String createJSON(const Sample& sample) {
  String json;
  json.reserve(100);
  json = "{\"samples\":[{\"time_ms\":";
  json += String(sample.time_ms);
  json += ",\"current_uA\":";
  json += String(sample.current_uA, 6);
  json += "}]}";
  return json;
}

void senderTask(void* parameter) {
  Sample sample;
  bool pending = false;
  bool wasConnected = false;
  String payload;
  while (true) {
    if (WiFi.status() != WL_CONNECTED) {
      if (wasConnected) Serial.println("Wi-Fi disconnected");
      wasConnected = false;
      WiFi.reconnect();
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    if (!wasConnected) {
      Serial.print("ESP32 IP: ");
      Serial.println(WiFi.localIP());
      wasConnected = true;
    }
    // One queue item is already an average of 50 measurements.
    if (!pending) {
      if (xQueueReceive(sampleQueue, &sample, pdMS_TO_TICKS(1000)) != pdTRUE)
        continue;
      payload = createJSON(sample);
      pending = true;
    }
    WiFiClient client;
    HTTPClient http;
    http.setConnectTimeout(3000);
    http.setTimeout(5000);
    int code = -1;
    if (http.begin(client, serverURL)) {
      http.addHeader("Content-Type", "application/json");
      code = http.POST(payload);
      if (code > 0) {
        String response = http.getString();
        Serial.printf("Server response: %s\n", response.c_str());
      }
      http.end();
    }
    if (code >= 200 && code < 300) {
      pending = false;
      Serial.printf("Sent t=%lu ms, HTTP %d\n", (unsigned long)sample.time_ms, code);
    } else {
      Serial.printf("HTTP %d; retaining value for retry\n", code);
      vTaskDelay(pdMS_TO_TICKS(2000));
    }
  }
}


const char PAGE[] PROGMEM = R"rawliteral(
<!doctype html>
<html lang="ru">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32 — измеритель тока</title>
<style>
*{box-sizing:border-box}body{font:16px Arial,sans-serif;background:#f3f3f3;margin:15px;color:#222}
.box{background:white;padding:16px;margin:0 auto 14px;border-radius:10px;max-width:1100px}
h1,h2{margin:0 0 12px}label{display:block;margin:12px 0 5px}
input,textarea,button{font:inherit;padding:9px;border:1px solid #aaa;border-radius:5px;max-width:100%}
input,textarea{width:100%}button{background:#1759a6;color:white;border:0;margin:10px 6px 0 0;cursor:pointer}
textarea{font-family:monospace;min-height:150px}#current{font-size:34px;font-weight:bold}
canvas{width:100%;height:auto;border:1px solid #bbb}table{width:100%;border-collapse:collapse}
td,th{padding:6px;text-align:right;border-bottom:1px solid #ddd}.scroll{max-height:330px;overflow:auto}
small{color:#555}output{display:block;white-space:pre-wrap;margin-top:10px}
</style>
</head>
<body>
<section class="box"><h1>Измерение тока</h1>
<div id="status">Ожидание данных...</div>
<div id="current">—</div>
<div>Без калибровки: <b id="raw">—</b></div>
</section>
<section class="box"><h2>График I(t)</h2><canvas id="graph" width="1000" height="360"></canvas>
<div class="scroll"><table><thead><tr><th>t от запуска, с</th><th>Без коррекции, мкА</th><th>Результат, мкА</th></tr></thead><tbody id="rows"></tbody></table></div></section>
<section class="box"><h2>Настройка Wi-Fi и Linux-сервера</h2>
<form id="netForm">
<label>SSID (Wi-Fi 2,4 ГГц)</label><input name="ssid" id="ssid" required maxlength="32">
<label>Пароль сети</label><input name="password" type="password" maxlength="63" autocomplete="new-password">
<small>Введите пароль заново при сохранении. Пустое поле — открытая сеть.</small>
<label>IPv4 сервера</label><input name="ip" id="ip" required placeholder="192.168.0.250">
<label>Порт</label><input name="port" id="port" type="number" min="1" max="65535" required>
<button type="submit">Сохранить сеть</button>
<output id="netMsg"></output>
</form><small>Режим AP не меняется. Для подключения к серверу перезапустите ESP32 без зажатой кнопки.</small></section>
<section class="box"><h2>Кусочно-линейная калибровка</h2>
<p>Введите 2–32 пары: измеренный ток; эталонный ток (мкА), по одной паре на строку.
Десятичный разделитель — точка. Измеренные значения должны строго возрастать.</p>
<textarea id="points" placeholder="измеренный;эталонный"></textarea>
<label>Эталонный ток, мкА (для добавления текущего измерения)</label><input type="number" id="reference" min="0" step="any">
<button id="capture">Добавить показание без коррекции</button>
<button id="saveCal">Сохранить калибровку</button>
<button id="clearCal">Отключить калибровку</button>
<output id="calMsg"></output>
<small>Вне калибровочного диапазона результат не выдаётся. Без таблицы выдаются некалиброванные измерения.</small>
</section>
<script>
const el=id=>document.getElementById(id);
let latest=null, latestWall=0;
const fmt=v=>v===null?'—':v.toFixed(4);
async function get(url){const r=await fetch(url,{cache:'no-store'});if(!r.ok)throw Error(await r.text());return r.json();}
async function post(url,params){const r=await fetch(url,{method:'POST',body:params});const msg=await r.text();if(!r.ok)throw Error(msg);return msg;}
function draw(d){
 const c=el('graph'),g=c.getContext('2d'),L=80,R=25,T=20,B=42,W=c.width-L-R,H=c.height-T-B;
 g.clearRect(0,0,c.width,c.height);g.font='14px Arial';g.strokeStyle='#999';g.fillStyle='#222';
 g.beginPath();g.moveTo(L,T);g.lineTo(L,T+H);g.lineTo(L+W,T+H);g.stroke();
 g.fillText('I, мкА',8,15);g.fillText('t, с',c.width-40,c.height-8);
 const v=d.i.filter(Number.isFinite);if(!v.length)return;
 let lo=Math.min(...v),hi=Math.max(...v),pad=Math.max((hi-lo)*0.1,0.01);
 lo=Math.max(0,lo-pad);hi+=pad;
 const last=d.t[d.t.length-1],first=Math.max(0,last-59000),span=Math.max(1000,last-first);
 for(let j=0;j<=4;j++){let y=T+H*j/4;g.fillText((hi-(hi-lo)*j/4).toFixed(3),3,y+5);
 g.beginPath();g.moveTo(L,y);g.lineTo(L+W,y);g.strokeStyle='#eee';g.stroke();}
 for(let j=0;j<=4;j++){let x=L+W*j/4;g.fillText(((first+span*j/4)/1000).toFixed(1),x-15,T+H+20);}
 g.strokeStyle='#1759a6';g.lineWidth=2;g.beginPath();let pen=false;
 for(let j=0;j<d.t.length;j++){
   if(d.i[j]===null || d.t[j]<first){pen=false;continue;}
   const x=L+(d.t[j]-first)/span*W,y=T+(hi-d.i[j])/(hi-lo)*H;
   if(pen && d.t[j]-d.t[j-1]<1500)g.lineTo(x,y);else g.moveTo(x,y);pen=true;
 }
 g.stroke();g.lineWidth=1;
}
async function update(){
 try{
 const d=await get('/api');latest=d;latestWall=Date.now();
 el('status').textContent=d.status;
 el('current').textContent=fmt(d.current)+' мкА';
 el('raw').textContent=fmt(d.raw)+' мкА';
 draw(d);const body=el('rows');body.replaceChildren();
 for(let j=d.t.length-1;j>=0;j--){const row=body.insertRow();row.insertCell().textContent=(d.t[j]/1000).toFixed(3);
 row.insertCell().textContent=fmt(d.rawHistory[j]);row.insertCell().textContent=fmt(d.i[j]);}
 }catch(e){latest=null;el('status').textContent='Нет связи с ESP32';el('current').textContent='—';el('raw').textContent='—';}
 finally{setTimeout(update,1000);}
}
async function init(){
 try{const d=await get('/settings');el('ssid').value=d.ssid;el('ip').value=d.ip;el('port').value=d.port;
 el('points').value=d.points.map(p=>p.join(';')).join('\n');}
 catch(e){el('netMsg').textContent=e.message;}
}
el('netForm').onsubmit=async e=>{
 e.preventDefault();try{el('netMsg').textContent=await post('/network',new URLSearchParams(new FormData(e.target)));}
 catch(e){el('netMsg').textContent=e.message;}
};
el('capture').onclick=()=>{
 const ref=el('reference').value;
 if(!latest||Date.now()-latestWall>2500||latest.raw===null||ref===''||!Number.isFinite(Number(ref))||Number(ref)<0){
 el('calMsg').textContent='Нужно свежее измерение и корректный эталонный ток.';return;}
 const point=latest.raw+';'+Number(ref);el('points').value+=(el('points').value.trim()?'\n':'')+point;
 el('calMsg').textContent='Точка добавлена. Сохраните таблицу после набора всех точек.';
};
async function saveCalibration(points){try{el('calMsg').textContent=await post('/calibration',new URLSearchParams({points}));}
 catch(e){el('calMsg').textContent=e.message;}}
el('saveCal').onclick=()=>{if(el('points').value.trim())saveCalibration(el('points').value);else el('calMsg').textContent='Введите минимум две точки.';};
el('clearCal').onclick=async()=>{if(confirm('Удалить сохранённую калибровку?')){await saveCalibration('');await init();}};
init();update();
</script></body></html>
)rawliteral";

String jsonNumber(float n) {
  return isfinite(n) ? String(n, 6) : String("null");
}

String jsonString(const String& s) {
  String out = "\"";
  for (unsigned int i = 0; i < s.length(); ++i) {
    unsigned char c = s[i];
    if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
    else if (c < 32) { char buf[7]; snprintf(buf, sizeof(buf), "\\u%04x", unsigned(c)); out += buf; }
    else out += char(c);
  }
  out += '"';
  return out;
}

void sendJSON(const String& json) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", json);
}

void handleAPI() {
  Reading snapshot[HISTORY_SIZE];
  int count;
  bool calibrated;
  xSemaphoreTake(dataMutex, portMAX_DELAY);
  count = sampleCount;
  int first = count < HISTORY_SIZE ? 0 : writeIndex;
  for (int i = 0; i < count; ++i) snapshot[i] = history[(first+i)%HISTORY_SIZE];
  calibrated = calibration.count >= 2;
  xSemaphoreGive(dataMutex);
  Reading last = {};
  last.raw_uA = last.current_uA = NAN;
  if (count) last = snapshot[count-1];
  bool stale = !count || millis() - last.time_ms > 2500;
  String status;
  if (stale) { status = "Ожидание актуальных измерений"; last.raw_uA = last.current_uA = NAN; last.validRaw = last.validCal = 0; }
  else if (last.validRaw != SAMPLE_RATE) status = "Ошибка АЦП или перегрузка диапазона";
  else if (last.validCal != SAMPLE_RATE) status = "Вне диапазона калибровки";
  else status = calibrated ? "Калибровка включена" : "Калибровка не задана: исходные значения";

  String json;
  json.reserve(5500);
  json = "{\"status\":"; json += jsonString(status);
  json += ",\"current\":"; json += jsonNumber(last.current_uA);
  json += ",\"raw\":"; json += jsonNumber(last.raw_uA);
  json += ",\"validRaw\":"; json += String(last.validRaw);
  json += ",\"validCal\":"; json += String(last.validCal);
  json += ",\"t\":[";
  for (int i=0;i<count;++i) { if(i)json+=","; json+=String(snapshot[i].time_ms); }
  json += "],\"i\":[";
  for (int i=0;i<count;++i) { if(i)json+=","; json+=jsonNumber(snapshot[i].current_uA); }
  json += "],\"rawHistory\":[";
  for (int i=0;i<count;++i) { if(i)json+=","; json+=jsonNumber(snapshot[i].raw_uA); }
  json += "]}";
  sendJSON(json);
}

void handleSettings() {
  String json = "{\"ssid\":";
  json += jsonString(String(network.ssid));
  json += ",\"ip\":"; json += jsonString(String(network.ip));
  json += ",\"port\":"; json += String(network.port);
  json += ",\"points\":[";
  Calibration c;
  xSemaphoreTake(dataMutex, portMAX_DELAY);
  c = calibration;
  xSemaphoreGive(dataMutex);
  for (uint32_t i=0;i<c.count;++i) {
    if (i) json += ",";
    json += "["; json += String(c.measured[i], 6);
    json += ","; json += String(c.reference[i], 6); json += "]";
  }
  json += "]}";
  sendJSON(json);
}

void reply(int code, const char* msg) {
  server.send(code, "text/plain; charset=utf-8", msg);
}

void handleNetwork() {
  if (!nvsOK) { reply(500,"NVS недоступна"); return; }
  if (!server.hasArg("ssid") || !server.hasArg("password") ||
      !server.hasArg("ip") || !server.hasArg("port")) {
    reply(400,"Заполните поля"); return;
  }
  String ssid = server.arg("ssid"), password = server.arg("password");
  String ip = server.arg("ip"), p = server.arg("port");
  ip.trim(); p.trim();
  if (!ssid.length() || ssid.length()>32 || password.length()>63 ||
      ip.length()>15 || !validIP(ip) || !p.length() || p.length()>5) {
    reply(400,"Некорректные параметры сети"); return;
  }
  for (unsigned int i=0;i<p.length();++i) {
    if (p[i]<'0'||p[i]>'9') { reply(400,"Некорректный порт"); return; }
  }
  long port = p.toInt();
  if (port<1||port>65535) { reply(400,"Некорректный порт"); return; }
  NetworkConfig n = {};
  n.version=1; n.port=uint16_t(port);
  ssid.toCharArray(n.ssid,sizeof(n.ssid));
  password.toCharArray(n.password,sizeof(n.password));
  ip.toCharArray(n.ip,sizeof(n.ip));
  if (!validNetwork(n)) { reply(400,"Пароль: 8–63 символа или пустой для открытой сети"); return; }
  if (prefs.putBytes("net_v1",&n,sizeof(n)) != sizeof(n)) {
    reply(500,"Не удалось записать настройки"); return;
  }
  network=n; networkReady=true;
  reply(200,"Сохранено. Для режима сервера перезапустите ESP32 без кнопки.");
}

bool parseFloatStrict(String s, float& value) {
  s.trim();
  if (!s.length()) return false;
  char* end;
  value = strtof(s.c_str(), &end);
  return end != s.c_str() && *end == '\0' && isfinite(value);
}

bool parseCalibration(String input, Calibration& c) {
  c = {};
  c.version = 1;
  input.trim();
  if (!input.length()) return true;
  if (input.length() > 3000) return false;
  unsigned int start=0;
  while (start<input.length()) {
    int stop=input.indexOf('\n',start);
    if (stop<0) stop=input.length();
    String line=input.substring(start,stop);line.trim();
    start=stop+1;
    if (!line.length()) continue;
    int sep=line.indexOf(';');
    if (sep<0 || c.count>=MAX_CAL) return false;
    if (!parseFloatStrict(line.substring(0,sep),c.measured[c.count]) ||
        !parseFloatStrict(line.substring(sep+1),c.reference[c.count])) return false;
    ++c.count;
  }
  return validCalibration(c);
}

void handleCalibration() {
  if (!nvsOK) { reply(500,"NVS недоступна"); return; }
  if (!server.hasArg("points")) { reply(400,"Нет таблицы"); return; }
  Calibration c;
  if (!parseCalibration(server.arg("points"),c)) {
    reply(400,"Нужны 2–32 пары: x;y. x строго возрастают, y не убывают. Числа неотрицательные."); return;
  }
  if (prefs.putBytes("cal_v1",&c,sizeof(c)) != sizeof(c)) {
    reply(500,"Не удалось сохранить калибровку"); return;
  }
  xSemaphoreTake(dataMutex,portMAX_DELAY);
  calibration=c;
  ++calGeneration;
  sampleCount=0; writeIndex=0; // do not mix old and new calibration on graph
  xSemaphoreGive(dataMutex);
  reply(200,c.count ? "Калибровка сохранена и применяется со следующего полного блока." :
                     "Калибровка отключена. Выдаются исходные значения.");
}


void setup() {
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  delay(40); // allow input to settle
  apMode = digitalRead(BUTTON_PIN) == LOW;
  Serial.begin(115200);
  Serial.println(apMode ? "Mode: AP / demo / setup" : "Mode: STA / Linux");
  loadSettings();
  Wire.begin(SDA_PIN,SCL_PIN);
  Wire.setTimeOut(4); // bounded I2C failures; ADS conversion is polled
  Serial.println(checkADS() ? "ADS1115 found" : "ADS1115 not found; will retry measurements");
  dataMutex = xSemaphoreCreateMutex();
  if (!dataMutex) { Serial.println("Mutex allocation failed"); return; }

  if (apMode) {
    WiFi.mode(WIFI_AP);
    if (!WiFi.softAPConfig(apIP,apIP,subnet) || !WiFi.softAP(AP_SSID,AP_PASS)) {
      Serial.println("AP startup failed"); return;
    }
    server.on("/",HTTP_GET,[]{server.send_P(200,"text/html; charset=utf-8",PAGE);});
    server.on("/api",HTTP_GET,handleAPI);
    server.on("/settings",HTTP_GET,handleSettings);
    server.on("/network",HTTP_POST,handleNetwork);
    server.on("/calibration",HTTP_POST,handleCalibration);
    server.begin();
    webReady = true;
    Serial.print("AP IP: "); Serial.println(WiFi.softAPIP());
  } else {
    WiFi.mode(WIFI_STA);
    if (!networkReady) {
      Serial.println("No saved network. Restart holding GPIO33 to configure.");
      return; // NO automatic AP switch, per requirement
    }
    serverURL = "http://";
    serverURL += network.ip;
    serverURL += ":";
    serverURL += String(network.port);
    serverURL += SERVER_PATH;
    sampleQueue=xQueueCreate(QUEUE_SIZE,sizeof(Sample));
    if (!sampleQueue) { Serial.println("Queue allocation failed"); return; }
    WiFi.setAutoReconnect(true);
    WiFi.begin(network.ssid, network.password[0] ? network.password : nullptr);
    Serial.print("Server: "); Serial.println(serverURL);
    if (xTaskCreate(senderTask,"sender",8192,nullptr,1,nullptr)!=pdPASS) {
      Serial.println("Sender task creation failed"); return;
    }
  }
  if (xTaskCreate(measurementTask,"measurement",6144,nullptr,2,nullptr)!=pdPASS)
    Serial.println("Measurement task creation failed");
}

void loop() {
  if (webReady) server.handleClient();
  delay(2);
}
