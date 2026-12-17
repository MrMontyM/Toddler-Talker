/*
  Toddler Talker - firmware v0.1 (DRAFT, not yet run on hardware)

  Target : ESP32-S3 (Arduino-ESP32 core 3.x)
  Parts  : PN532 (I2C), MAX98357A I2S amp + speaker, INMP441 I2S mic,
           3 buttons (YES, NO, recessed ADMIN)
  Board settings (Arduino IDE): ESP32S3 Dev Module, USB CDC On Boot = Enabled,
           Flash 4MB (QIO), PSRAM = QSPI PSRAM, Partition = "No OTA (2MB APP/2MB SPIFFS)"
  Libraries: Adafruit PN532 (+ Adafruit BusIO). ESP_I2S and LittleFS ship with the core.

  How it behaves
  - NORMAL: tap a tag -> speaks its word. YES button says "yes", NO button says "no".
  - ADMIN button (recessed) toggles LEARN mode.
  - LEARN: NO = next, YES = accept. Categories first, then words, then
    "add a word" and "back" at the end of every category.
      NO held 2 s  : go back one level (at the top level: leave learn mode)
      YES on word  : tap one or more stickers/cards -> they all play that word. YES = done.
      YES held 5 s : record your own voice for that word.
  - Record flow: prompt, beep, 2 s wait, beep, 3 s recording, playback.
      YES keeps it, NO re-records.
      YES after a SILENT recording: preset word -> back to default voice,
                                    custom word -> word removed.
  - Many tags can point at one word. A word's recording replaces the default for all of them.

  Files on the LittleFS partition
    /d/<slot>.wav   default voice for a preset slot (16 kHz, 16-bit, mono)
    /r/<slot>.wav   your recording (overrides default; custom words only have this)
    /p/<name>.wav   spoken prompts (see PROMPTS at the bottom)
    /tags.txt       "<UIDHEX> <slot>" per line
    /custom.txt     "<slot> <category>" per line
    /next.txt       next custom slot number (slot numbers are never reused)

  A missing clip is NOT fatal: it plays a short low beep and prints the path on Serial.
  That lets you test the whole flow before the voice files exist.
*/

#include <Arduino.h>
#include <Wire.h>
#include <LittleFS.h>
#include <ESP_I2S.h>
#include <Adafruit_PN532.h>
#include <vector>
#include <algorithm>

// ------------------------------------------------------------------
// PIN MAP - placeholders. Check every one against YOUR board's pinout.
// Avoid strapping pins (0, 3, 45, 46) and USB pins (19, 20).
// ------------------------------------------------------------------
#define PIN_I2S_BCLK  4    // MAX98357A BCLK
#define PIN_I2S_LRC   5    // MAX98357A LRC
#define PIN_I2S_DOUT  6    // MAX98357A DIN
#define PIN_AMP_SD    7    // MAX98357A SD (HIGH = on, LOW = shutdown)
#define PIN_MIC_SCK   8    // INMP441 SCK
#define PIN_MIC_WS    9    // INMP441 WS   (INMP441 L/R pin to GND = left)
#define PIN_MIC_SD    10   // INMP441 SD
#define PIN_PN_SDA    1
#define PIN_PN_SCL    2
#define PIN_PN_IRQ    11
#define PIN_PN_RST    12
#define PIN_BTN_YES   13   // active LOW to GND (internal pull-up)
#define PIN_BTN_NO    14
#define PIN_BTN_ADMIN 15

// ------------------------------------------------------------------
// Tuning
// ------------------------------------------------------------------
const uint32_t SAMPLE_RATE   = 16000;
const uint32_t REC_SECONDS   = 6;
const size_t   REC_SAMPLES   = SAMPLE_RATE * REC_SECONDS;
const int      VOL_NUM = 6, VOL_DEN = 10;   // playback volume cap (60 %)
const int      SILENCE_PEAK  = 600;         // below this peak (after gain) = "blank". Tune from Serial.
const uint32_t YES_HOLD_MS   = 5000;
const uint32_t NO_HOLD_MS    = 2000;
const uint32_t LEARN_IDLE_MS = 90000;       // leave learn mode after this long idle
const uint32_t TAG_WINDOW_MS = 10000;       // sticker-tapping window after accepting a word
const size_t   MIN_FREE_BYTES = 130000;     // refuse "add a word" below this

// ------------------------------------------------------------------
// Word list. SLOT NUMBERS COME FROM POSITION: PRESET_BASE + index.
// NEVER reorder or delete entries. Only append new ones at the END.
// (Draft list - edit BEFORE the first real use, then freeze it.)
// ------------------------------------------------------------------
const char* CATS[] = { "objects", "people", "manners", "food", "places", "feelings" };
const int NCATS = sizeof(CATS) / sizeof(CATS[0]);

struct Word { const char* name; uint8_t cat; };
const Word WORDS[] = {
  {"chair",0},{"table",0},{"fridge",0},{"door",0},{"bed",0},{"window",0},{"light",0},{"couch",0},
  {"mom",1},{"dad",1},{"grandma",1},{"grandpa",1},{"baby",1},{"friend",1},
  {"please",2},{"thanks",2},{"sorry",2},{"hello",2},{"goodbye",2},{"help",2},{"more",2},{"finished",2},
  {"water",3},{"milk",3},{"juice",3},{"snack",3},{"banana",3},{"apple",3},{"bread",3},
  {"home",4},{"outside",4},{"bathroom",4},{"kitchen",4},{"bedroom",4},{"car",4},{"park",4},
  {"happy",5},{"sad",5},{"hurt",5},{"tired",5},{"hungry",5},{"scared",5}
};
const int NWORDS = sizeof(WORDS) / sizeof(WORDS[0]);

const int SLOT_YES = 1, SLOT_NO = 2, PRESET_BASE = 10, CUSTOM_BASE = 1000;

// ------------------------------------------------------------------
// State
// ------------------------------------------------------------------
struct TagMap { String uid; int slot; };
struct Custom { int slot; uint8_t cat; };
std::vector<TagMap> tags;
std::vector<Custom> customs;
int nextCustomId = CUSTOM_BASE;

I2SClass spk, mic;
Adafruit_PN532 nfc(PIN_PN_IRQ, PIN_PN_RST, &Wire);
int16_t* recBuf = nullptr;

String lastUid = "";
uint32_t lastSeen = 0;

// ------------------------------------------------------------------
// Little helpers
// ------------------------------------------------------------------
static void put16(uint8_t* p, uint16_t v) { p[0] = v & 0xFF; p[1] = v >> 8; }
static void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (v >> (8 * i)) & 0xFF; }

String defPath(int slot)           { return "/d/" + String(slot) + ".wav"; }
String recPath(int slot)           { return "/r/" + String(slot) + ".wav"; }
String promptPath(const String& n) { return "/p/" + n + ".wav"; }

// ------------------------------------------------------------------
// Persistence
// ------------------------------------------------------------------
void loadTags() {
  tags.clear();
  File f = LittleFS.open("/tags.txt", "r");
  if (!f) return;
  while (f.available()) {
    String line = f.readStringUntil('\n'); line.trim();
    int sp = line.indexOf(' ');
    if (sp < 0) continue;
    tags.push_back({ line.substring(0, sp), (int)line.substring(sp + 1).toInt() });
  }
  f.close();
}
void saveTags() {
  File f = LittleFS.open("/tags.txt", "w");
  for (auto& t : tags) f.printf("%s %d\n", t.uid.c_str(), t.slot);
  f.close();
}
void loadCustoms() {
  customs.clear();
  File f = LittleFS.open("/custom.txt", "r");
  if (f) {
    while (f.available()) {
      String line = f.readStringUntil('\n'); line.trim();
      int sp = line.indexOf(' ');
      if (sp < 0) continue;
      customs.push_back({ (int)line.substring(0, sp).toInt(), (uint8_t)line.substring(sp + 1).toInt() });
    }
    f.close();
  }
  File n = LittleFS.open("/next.txt", "r");
  if (n) { int v = n.readStringUntil('\n').toInt(); if (v >= CUSTOM_BASE) nextCustomId = v; n.close(); }
}
void saveCustoms() {
  File f = LittleFS.open("/custom.txt", "w");
  for (auto& c : customs) f.printf("%d %d\n", c.slot, (int)c.cat);
  f.close();
  File n = LittleFS.open("/next.txt", "w");
  n.printf("%d\n", nextCustomId);
  n.close();
}

int slotForUid(const String& u) {
  for (auto& t : tags) if (t.uid == u) return t.slot;
  return 0;
}
void removeTagUid(const String& u) {
  for (size_t i = 0; i < tags.size(); i++) if (tags[i].uid == u) { tags.erase(tags.begin() + i); return; }
}

// ------------------------------------------------------------------
// Audio out
// ------------------------------------------------------------------
void audioInit() {
  spk.setPins(PIN_I2S_BCLK, PIN_I2S_LRC, PIN_I2S_DOUT);
  if (!spk.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO))
    Serial.println("speaker I2S begin FAILED");
  mic.setPins(PIN_MIC_SCK, PIN_MIC_WS, -1, PIN_MIC_SD);
  if (!mic.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT))
    Serial.println("mic I2S begin FAILED");
}

static inline int16_t volScale(int16_t s) { return (int16_t)(((int32_t)s * VOL_NUM) / VOL_DEN); }

// mono 16-bit samples -> stereo frames (MAX98357A mixes L+R, so duplicate)
void writeMono(const int16_t* s, size_t n) {
  static int16_t st[512];
  size_t i = 0;
  while (i < n) {
    size_t m = std::min<size_t>(256, n - i);
    for (size_t k = 0; k < m; k++) { int16_t v = volScale(s[i + k]); st[2 * k] = v; st[2 * k + 1] = v; }
    spk.write((uint8_t*)st, m * 4);
    i += m;
  }
}
void flushSilence() {
  static int16_t z[512];
  memset(z, 0, sizeof(z));
  spk.write((uint8_t*)z, sizeof(z));
}
void ampOn()  { digitalWrite(PIN_AMP_SD, HIGH); delay(5); }
void ampOff() { digitalWrite(PIN_AMP_SD, LOW); }

void beep(int hz, int ms) {
  ampOn();
  size_t n = (size_t)SAMPLE_RATE * ms / 1000;
  static int16_t b[256];
  float ph = 0, inc = 2.0f * PI * hz / SAMPLE_RATE;
  size_t i = 0;
  while (i < n) {
    size_t m = std::min<size_t>(256, n - i);
    for (size_t k = 0; k < m; k++) { b[k] = (int16_t)(sinf(ph) * 6000.0f); ph += inc; }
    writeMono(b, m);
    i += m;
  }
  flushSilence();
  ampOff();
}

// ------------------------------------------------------------------
// Buttons
// ------------------------------------------------------------------
struct Btn { uint8_t pin; bool down; bool longDone; uint32_t t0; uint32_t lastChange; };
Btn bYes{ PIN_BTN_YES, false, false, 0, 0 };
Btn bNo{ PIN_BTN_NO, false, false, 0, 0 };
Btn bAdmin{ PIN_BTN_ADMIN, false, false, 0, 0 };
enum Ev { EV_NONE, EV_SHORT, EV_LONG };

// SHORT fires on release; LONG fires once when held for longMs (no SHORT after it).
Ev pollBtn(Btn& b, uint32_t longMs) {
  bool p = !digitalRead(b.pin);
  uint32_t now = millis();
  if (p && !b.down) {
    if (now - b.lastChange < 30) return EV_NONE;
    b.down = true; b.longDone = false; b.t0 = now; b.lastChange = now;
    return EV_NONE;
  }
  if (p && b.down && !b.longDone && now - b.t0 >= longMs) { b.longDone = true; return EV_LONG; }
  if (!p && b.down) {
    if (now - b.lastChange < 30) return EV_NONE;
    b.down = false; b.lastChange = now;
    return b.longDone ? EV_NONE : EV_SHORT;
  }
  return EV_NONE;
}
bool anyButtonDown() { return !digitalRead(PIN_BTN_YES) || !digitalRead(PIN_BTN_NO); }

// ------------------------------------------------------------------
// WAV playback (expects 16 kHz / 16-bit / mono PCM)
// ------------------------------------------------------------------
bool wavOpen(File& f, uint32_t& dataLen) {
  uint8_t h[12];
  if (f.read(h, 12) != 12) return false;
  if (memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) return false;
  while (f.available() >= 8) {
    uint8_t ch[8];
    if (f.read(ch, 8) != 8) return false;
    uint32_t sz = ch[4] | (ch[5] << 8) | (ch[6] << 16) | ((uint32_t)ch[7] << 24);
    if (!memcmp(ch, "data", 4)) { dataLen = sz; return true; }
    f.seek(f.position() + sz + (sz & 1));
  }
  return false;
}

// returns true if played to the end, false if missing/bad/interrupted
bool playFile(const String& path, bool interruptible) {
  File f = LittleFS.open(path, "r");
  if (!f) { Serial.printf("MISSING %s\n", path.c_str()); beep(300, 120); return false; }
  uint32_t len = 0;
  if (!wavOpen(f, len)) { Serial.printf("BAD WAV %s\n", path.c_str()); f.close(); return false; }
  ampOn();
  static int16_t buf[512];
  uint32_t left = len;
  bool aborted = false;
  while (left) {
    size_t want = std::min<uint32_t>(left, (uint32_t)sizeof(buf));
    int got = f.read((uint8_t*)buf, want);
    if (got <= 0) break;
    writeMono(buf, got / 2);
    left -= got;
    if (interruptible && anyButtonDown()) { aborted = true; break; }
  }
  f.close();
  flushSilence();
  ampOff();
  return !aborted;
}

bool playPrompt(const String& name, bool intr = false) { return playFile(promptPath(name), intr); }

bool playSlot(int slot, bool intr = false) {
  String r = recPath(slot);
  if (LittleFS.exists(r)) return playFile(r, intr);
  return playFile(defPath(slot), intr);
}

// ------------------------------------------------------------------
// Recording
// ------------------------------------------------------------------
size_t recordClip() {
  ampOff();
  static int32_t raw[256];
  for (int i = 0; i < 7; i++) mic.readBytes((char*)raw, sizeof(raw));   // discard ~100 ms settle
  size_t n = 0, quiet = 0;
  bool heard = false;
  while (n < REC_SAMPLES) {
    size_t want = std::min<size_t>(256, REC_SAMPLES - n);
    size_t got = mic.readBytes((char*)raw, want * 4) / 4;
    if (!got) break;
    int32_t lo = 32767, hi = -32768;
    for (size_t i = 0; i < got; i++) {
      int32_t v = raw[i] >> 14;                       // 24-bit mic data, +12 dB gain
      if (v > 32767) v = 32767;
      if (v < -32768) v = -32768;
      if (v < lo) lo = v;
      if (v > hi) hi = v;
      recBuf[n++] = (int16_t)v;
    }
    if ((hi - lo) / 2 >= SILENCE_PEAK) { heard = true; quiet = 0; }
    else quiet += got;
    if (heard && quiet >= SAMPLE_RATE * 8 / 10) break;  // stop after 0.8 s of quiet
  }
  return n;
}
// remove DC, trim silence at both ends, normalize. false = blank recording.
bool processClip(size_t& n) {
  if (!n) return false;
  int64_t sum = 0;
  for (size_t i = 0; i < n; i++) sum += recBuf[i];
  int dc = (int)(sum / (int64_t)n);
  int peak = 0;
  for (size_t i = 0; i < n; i++) {
    int v = recBuf[i] - dc;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    recBuf[i] = (int16_t)v;
    if (abs(v) > peak) peak = abs(v);
  }
  Serial.printf("clip peak=%d (silence threshold %d)\n", peak, SILENCE_PEAK);
  if (peak < SILENCE_PEAK) return false;
  int thr = peak / 8;
  size_t a = 0, b = n;
  while (a < n && abs(recBuf[a]) < thr) a++;
  while (b > a && abs(recBuf[b - 1]) < thr) b--;
  a = (a > 1600) ? a - 1600 : 0;                      // keep 100 ms lead-in
  b = std::min<size_t>(n, b + 2400);                  // keep 150 ms tail
  if (a > 0) memmove(recBuf, recBuf + a, (b - a) * 2);
  n = b - a;
  float g = 28000.0f / (float)peak;
  if (g > 8.0f) g = 8.0f;
  for (size_t i = 0; i < n; i++) {
    int32_t v = (int32_t)(recBuf[i] * g);
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    recBuf[i] = (int16_t)v;
  }
  return true;
}

void writeWav(const String& path, const int16_t* s, size_t n) {
  File f = LittleFS.open(path, "w");
  uint32_t dl = (uint32_t)n * 2;
  uint8_t h[44];
  memcpy(h, "RIFF", 4);          put32(h + 4, 36 + dl);
  memcpy(h + 8, "WAVEfmt ", 8);  put32(h + 16, 16);
  put16(h + 20, 1);             put16(h + 22, 1);
  put32(h + 24, SAMPLE_RATE);   put32(h + 28, SAMPLE_RATE * 2);
  put16(h + 32, 2);             put16(h + 34, 16);
  memcpy(h + 36, "data", 4);    put32(h + 40, dl);
  f.write(h, 44);
  f.write((const uint8_t*)s, dl);
  f.close();
}

void playBuf(size_t n) {
  ampOn();
  writeMono(recBuf, n);
  flushSilence();
  ampOff();
}

// ------------------------------------------------------------------
// NFC
// ------------------------------------------------------------------
bool readTag(String& uidHex) {
  uint8_t uid[7], len = 0;
  if (!nfc.readPassiveTargetID(PN532_MIFARE_ISO14443A, uid, &len, 40)) return false;
  uidHex = "";
  for (uint8_t i = 0; i < len; i++) { char b[3]; snprintf(b, sizeof(b), "%02X", uid[i]); uidHex += b; }
  return true;
}
// true once per tap (a tag held on the reader does not repeat)
bool tapEvent(String& uid) {
  String u;
  if (!readTag(u)) return false;
  uint32_t now = millis();
  bool fresh = (u != lastUid) || (now - lastSeen > 1500);
  lastUid = u; lastSeen = now;
  if (fresh) { uid = u; return true; }
  return false;
}

// ------------------------------------------------------------------
// Flows
// ------------------------------------------------------------------
bool waitYes(uint32_t ms) {                 // YES -> true, NO or timeout -> false
  uint32_t t = millis();
  while (millis() - t < ms) {
    Ev y = pollBtn(bYes, YES_HOLD_MS), n = pollBtn(bNo, NO_HOLD_MS);
    if (y == EV_SHORT) return true;
    if (n == EV_SHORT) return false;
    delay(5);
  }
  return false;
}

void removeCustom(int slot) {
  for (size_t i = 0; i < customs.size(); i++) if (customs[i].slot == slot) { customs.erase(customs.begin() + i); break; }
  LittleFS.remove(recPath(slot));
  for (int i = (int)tags.size() - 1; i >= 0; i--) if (tags[i].slot == slot) tags.erase(tags.begin() + i);
  saveCustoms(); saveTags();
}

enum RecRes { REC_SAVED, REC_REVERTED, REC_REMOVED, REC_CANCEL };

// isNew = custom word that does not exist yet (nothing to remove if blank)
RecRes recordFlow(int slot, bool isNew) {
  bool isCustom = slot >= CUSTOM_BASE;
  bool first = true;
  for (;;) {
    playPrompt(first ? "recprompt" : "rerecord");
    first = false;
    beep(900, 150); delay(2000); beep(1200, 150); delay(100);
    size_t n = recordClip();
    bool ok = processClip(n);
    if (ok) playBuf(n);
    playPrompt("keepit");
    uint32_t t = millis();
    for (;;) {
      Ev y = pollBtn(bYes, YES_HOLD_MS), no = pollBtn(bNo, NO_HOLD_MS);
      if (y == EV_SHORT) {
        if (ok) { writeWav(recPath(slot), recBuf, n); return REC_SAVED; }
        if (isNew) { playPrompt("norec"); return REC_CANCEL; }
        if (isCustom) { removeCustom(slot); playPrompt("removed"); return REC_REMOVED; }
        LittleFS.remove(recPath(slot));
        playPrompt("fallback");
        return REC_REVERTED;
      }
      if (no == EV_SHORT) break;                     // re-record
      if (millis() - t > 30000) return REC_CANCEL;
      delay(5);
    }
  }
}

// after a word is accepted: every tag tapped now plays that word. YES = finished.
void assignStickers(int slot) {
  playPrompt("tapstickers");
  uint32_t t = millis();
  while (millis() - t < TAG_WINDOW_MS) {
    String uid;
    if (tapEvent(uid)) {
      int cur = slotForUid(uid);
      if (cur == slot) { playSlot(slot, true); t = millis(); continue; }
      if (cur) {                                     // belongs to another word
        playPrompt("alreadyused");
        if (!waitYes(5000)) { t = millis(); continue; }
        removeTagUid(uid);
      }
      tags.push_back({ uid, slot });
      saveTags();
      playSlot(slot);
      t = millis();
    }
    if (pollBtn(bYes, YES_HOLD_MS) == EV_SHORT) break;
    delay(5);
  }
  playPrompt("done");
}

void addWord(int cat) {
  if (LittleFS.totalBytes() - LittleFS.usedBytes() < MIN_FREE_BYTES) { playPrompt("listfull"); return; }
  int slot = nextCustomId++;
  saveCustoms();                                     // persist the counter first: ids are never reused
  if (recordFlow(slot, true) == REC_SAVED) {
    customs.push_back({ slot, (uint8_t)cat });
    saveCustoms();
    assignStickers(slot);
  }
}

// ------------------------------------------------------------------
// Learn mode (category menu)
// ------------------------------------------------------------------
enum { ET_WORD = 0, ET_ADD = 1, ET_BACK = 2 };
struct Entry { uint8_t type; int slot; };

void buildList(int cat, std::vector<Entry>& out) {
  out.clear();
  for (int i = 0; i < NWORDS; i++) if (WORDS[i].cat == cat) out.push_back({ ET_WORD, PRESET_BASE + i });
  for (auto& c : customs) if (c.cat == cat) out.push_back({ ET_WORD, c.slot });
  out.push_back({ ET_ADD, 0 });
  out.push_back({ ET_BACK, 0 });
}

void sayEntry(const Entry& e) {
  if (e.type == ET_WORD) playSlot(e.slot, true);
  else if (e.type == ET_ADD) playPrompt("addword", true);
  else playPrompt("back", true);
}

void learnMode() {
  playPrompt("learn");
  int level = 0, cat = 0, idx = 0;
  std::vector<Entry> list;
  uint32_t last = millis();
  auto say = [&]() {
    if (level == 0) playPrompt(String("cat") + String(idx), true);
    else sayEntry(list[idx]);
  };
  say();
  for (;;) {
    if (millis() - last > LEARN_IDLE_MS) break;
    if (pollBtn(bAdmin, 1000) == EV_SHORT) break;
    Ev n = pollBtn(bNo, NO_HOLD_MS);
    Ev y = pollBtn(bYes, YES_HOLD_MS);
    if (n == EV_NONE && y == EV_NONE) { delay(5); continue; }
    last = millis();
    int count = (level == 0) ? NCATS : (int)list.size();

    if (n == EV_SHORT) {                              // NO = next (loops)
      idx = (idx + 1) % count; say();
    } else if (n == EV_LONG) {                        // NO held = back one level / leave
      if (level == 1) { level = 0; idx = cat; say(); } else break;
    } else if (y == EV_SHORT) {                       // YES = accept
      if (level == 0) {
        cat = idx; level = 1; buildList(cat, list); idx = 0; say();
      } else {
        Entry e = list[idx];
        if (e.type == ET_BACK) { level = 0; idx = cat; say(); }
        else if (e.type == ET_ADD) {
          addWord(cat);
          buildList(cat, list);
          idx = std::min<int>(idx, (int)list.size() - 1);
          say();
        } else { assignStickers(e.slot); say(); }
      }
    } else if (y == EV_LONG && level == 1 && list[idx].type == ET_WORD) {   // YES held = record
      recordFlow(list[idx].slot, false);
      buildList(cat, list);
      if (idx >= (int)list.size()) idx = (int)list.size() - 1;
      say();
    }
  }
  playPrompt("exitlearn");
}

// ------------------------------------------------------------------
// Setup / loop
// ------------------------------------------------------------------
void serialCommands() {
  if (!Serial.available()) return;
  char c = Serial.read();
  if (c == 'f') Serial.printf("fs used %u / %u bytes\n", (unsigned)LittleFS.usedBytes(), (unsigned)LittleFS.totalBytes());
  if (c == 't') for (auto& t : tags) Serial.printf("%s -> %d\n", t.uid.c_str(), t.slot);
  if (c == 'c') for (auto& x : customs) Serial.printf("custom %d cat %d\n", x.slot, (int)x.cat);
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_AMP_SD, OUTPUT); ampOff();
  pinMode(PIN_BTN_YES, INPUT_PULLUP);
  pinMode(PIN_BTN_NO, INPUT_PULLUP);
  pinMode(PIN_BTN_ADMIN, INPUT_PULLUP);

  if (!LittleFS.begin(true)) Serial.println("LittleFS mount FAILED");
  LittleFS.mkdir("/r");
  loadTags(); loadCustoms();

  recBuf = (int16_t*)(psramFound() ? ps_malloc(REC_SAMPLES * 2) : malloc(REC_SAMPLES * 2));
  if (!recBuf) Serial.println("record buffer alloc FAILED");

  audioInit();

  Wire.begin(PIN_PN_SDA, PIN_PN_SCL, 100000);
  nfc.begin();
  uint32_t ver = nfc.getFirmwareVersion();
  if (!ver) { Serial.println("PN532 not found - check wiring and the I2C switch settings"); beep(200, 400); }
  else      { nfc.SAMConfig(); Serial.printf("PN532 fw %u.%u\n", (unsigned)((ver >> 16) & 0xFF), (unsigned)((ver >> 8) & 0xFF)); }

  Serial.printf("%d tags, %d custom words\n", (int)tags.size(), (int)customs.size());
  beep(1000, 80);
}

void loop() {
  serialCommands();

  String uid;
  if (tapEvent(uid)) {
    int s = slotForUid(uid);
    if (s) playSlot(s); else { Serial.printf("unassigned tag %s\n", uid.c_str()); beep(300, 150); }
  }

  Ev y = pollBtn(bYes, YES_HOLD_MS);
  Ev n = pollBtn(bNo, NO_HOLD_MS);
  if (y == EV_SHORT) playSlot(SLOT_YES);
  if (n == EV_SHORT) playSlot(SLOT_NO);

  if (pollBtn(bAdmin, 1000) == EV_SHORT) learnMode();
  delay(5);
}

/*
  PROMPTS needed in /p/ (16 kHz mono WAV). Suggested wording:
    learn        "Learn mode."
    exitlearn    "Leaving learn mode."
    cat0..cat5   the category names, in the order of CATS[]
    addword      "Add a word."
    back         "Back."
    tapstickers  "Tap the stickers or cards for this word, then press yes."
    alreadyused  "That sticker is already used. Press yes to move it, or no to leave it."
    done         "Done."
    recprompt    "Please say the one word or compound word clearly into the grabber, about 10 to 20 centimeters away.
                  Recording starts after the second beep."
    rerecord     "Let's try again." (shorter than recprompt on purpose)
    keepit       "Press yes to keep it, or no to record again. To go back to the default, record nothing and press yes."
    fallback     "No recording has been made. Using the fall back default recording."
    removed      "Word removed."
    norec        "No recording has been made."
    listfull     "The list is full."

  DEFAULT VOICES needed in /d/: slot 1 = "yes", slot 2 = "no",
  and PRESET_BASE + index for every entry of WORDS[] (chair = 10, table = 11, ...).
*/