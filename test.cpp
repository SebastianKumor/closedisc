// Runs the disc logic against a simulated drive: no hardware needed.
#define CLOSEDISC_TEST
#include "closedisc.cpp"
#include <functional>

struct Fake : Drive {
  int profile = 0x1B, status = 1, session = 1, sessions = 1, lastTrack = 2;
  uint32_t size = 4000, free = 0, nwa = 0, volume = 4000;
  bool track2Blank = true, fs = true, shortReads = false;
  int refuseBusy = 0, readyEarly = 0, closes = 0, accepted = 0;
  bool dropOnClose = false;
  Result readyAnswer = {Result::Ok, 0, 0, 0, 0};
  std::function<Result(uint32_t)> fault;

  static void put(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
  static uint8_t pattern(uint32_t lba) { return uint8_t(lba * 7 + 1); }
  void sector(uint32_t lba, uint8_t *b) {
    memset(b, pattern(lba), kSector);
    if (lba == 16 && fs) { memset(b, 0, kSector); memcpy(b, "\1CD001", 6); b[80] = volume; b[81] = volume >> 8; b[82] = volume >> 16; }
  }
  Result run(std::vector<uint8_t> c, void *buf, size_t len) override {
    Result ok = {Result::Ok, 0, 0, 0, len};
    uint8_t *b = (uint8_t *)buf;
    if (c[0] != 0x28 && len) memset(b, 0, len);
    switch (c[0]) {
      case 0x00: return readyAnswer;
      case 0x46: b[7] = profile; return ok;
      case 0x51:
        if (accepted && readyEarly-- <= 0) { status = 2; session = 3; }
        b[2] = session << 2 | status; b[4] = sessions; b[5] = 1; b[6] = lastTrack; return ok;
      case 0x52:
        if (c[5] == 1) { put(b + 12, nwa); b[7] = nwa ? 1 : 0; put(b + 16, free); put(b + 24, size); }
        else b[6] = track2Blank ? 0x40 : 0;
        return ok;
      case 0x25: put(b, size - 1); return ok;
      case 0x43: return ok;
      case 0x28: {
        uint32_t lba = be32(&c[2]), n = c[7] << 8 | c[8];
        Result worst = ok;
        for (uint32_t i = 0; i < n; i++) {
          if (lba + i >= size) return {Result::Sense, 5, 0x21, 0, 0};
          if (fault) { Result r = fault(lba + i); if (!r.ok()) return r; if (r.key) worst.key = r.key; }
          sector(lba + i, b + i * kSector);
        }
        if (shortReads) worst.got = len / 2;
        return worst;
      }
      case 0x5B:
        closes++;
        if (c[2] != 6) abort();
        if (dropOnClose) return {Result::Transport, 0, 0, 0, 0};
        if (refuseBusy-- > 0) return {Result::Sense, 2, 4, 8, 0};
        accepted++;
        return ok;
    }
    abort();
  }
};

static int failures = 0;
static void check(bool ok, const char *name) { fprintf(stderr, "%s %s\n", ok ? "ok  " : "FAIL", name); failures += !ok; }
static bool closeFails(Fake &f, const Image *img = nullptr) {
  try { return cmdClose(f, img, false, true) != 0 && !f.accepted; } catch (const Error &) { return !f.accepted; }
}
static std::string image(Fake &f, uint32_t sectors, int64_t flip = -1) {
  char path[] = "/tmp/closedisc-test-XXXXXX";
  int fd = mkstemp(path);
  for (uint32_t i = 0; i < sectors; i++) {
    uint8_t b[kSector];
    f.sector(i, b);
    if (int64_t(i) == flip) b[5] ^= 1;
    if (write(fd, b, kSector) != ssize_t(kSector)) abort();
  }
  close(fd);
  return path;
}
static Result sense(uint8_t k, uint8_t a) { return {Result::Sense, k, a, 0, 0}; }
static const Result good = {Result::Ok, 0, 0, 0, 0};

int main() {
  napFor = [](unsigned) -> unsigned { return 0; };
  if (!freopen("/dev/null", "w", stdout)) return 1;

  { Fake f; check(cmdClose(f, nullptr, false, true) == 0 && f.accepted == 1, "closes a complete unfinished DVD+R"); }
  { Fake f; f.refuseBusy = 3; check(cmdClose(f, nullptr, false, true) == 0 && f.closes == 4, "resends close when the drive was busy"); }
  { Fake f; f.readyEarly = 20; check(cmdClose(f, nullptr, false, true) == 0, "waits when the drive says ready too early"); }
  { Fake f; f.dropOnClose = true; bool t = false; try { cmdClose(f, nullptr, false, true); } catch (const Error &) { t = true; } check(t && f.closes == 1, "reports a dropout while closing"); }
  { Fake f; check(cmdClose(f, nullptr, false, false) == 1 && !f.closes, "does nothing without confirmation"); }
  { Fake f; f.volume = 8000; check(closeFails(f), "refuses a cut-off recording, even with --yes"); }
  { Fake f; f.fs = false; check(closeFails(f), "refuses when there is no file system"); }
  { Fake f; f.free = 1000; check(closeFails(f), "refuses a track that is still open"); }
  { Fake f; f.track2Blank = false; check(closeFails(f), "refuses several tracks"); }
  { Fake f; f.sessions = 2; check(closeFails(f), "refuses a later unfinished session"); }
  { Fake f; f.profile = 0x11; check(closeFails(f), "refuses DVD-R"); }
  { Fake f; f.status = 2; check(closeFails(f), "refuses a closed disc"); }
  { Fake f; f.status = 0; check(closeFails(f), "refuses a blank disc"); }
  { Fake f; f.fault = [](uint32_t l) { return l >= 2000 && l < 2100 ? sense(3, 0x11) : good; }; check(closeFails(f), "refuses a damaged disc"); }
  {
    Fake f; std::string p = image(f, 3985);
    { Image img(p); check(cmdClose(f, &img, true, true) == 0, "accepts an image shorter by burner padding"); }
    { Fake g; Image img(p); check(cmdTest(g, true, &img) == 0, "verify: match"); }
    unlink(p.c_str());
    p = image(f, 4000, 1234);
    { Fake g; Image img(p); check(cmdTest(g, true, &img) == 1, "verify: finds one changed bit"); }
    unlink(p.c_str());
    p = image(f, 3000);
    { Fake g; Image img(p); check(closeFails(g, &img), "refuses the wrong image"); }
    unlink(p.c_str());
  }
  { Fake f; f.status = 2; check(cmdTest(f, true, nullptr) == 0, "scan: good disc"); }
  { Fake f; f.status = 2; f.fault = [](uint32_t l) { return l == 900 ? sense(3, 0x11) : good; }; Report r = testDisc(f, f.size, true, nullptr); check(r.bad == kEcc && r.tested == 4000 && !r.healthy(), "scan: narrows damage to one block"); }
  { Fake f; f.fault = [](uint32_t l) { return l > 100 ? sense(5, 0x6F) : good; }; Report r = testDisc(f, f.size, true, nullptr); check(r.healthy() && !r.clean(), "scan: copy protection isn't damage"); }
  { Fake f; f.fault = [](uint32_t) { return sense(5, 0x64); }; Report r = testDisc(f, f.size, true, nullptr); check(!r.bad && !r.healthy(), "scan: audio isn't damage, but isn't a pass"); }
  { Fake f; f.fault = [](uint32_t) { Result r = good; r.key = 1; return r; }; Report r = testDisc(f, f.size, true, nullptr); check(r.clean() && r.weak, "scan: recovered reads count as readable"); }
  { Fake f; f.shortReads = true; Report r = testDisc(f, f.size, true, nullptr); check(!r.healthy(), "scan: short reads aren't good reads"); }
  { Fake f; f.readyAnswer = {Result::Transport, 0, 0, 0, 0}; f.fault = [](uint32_t) { return Result{Result::Transport, 0, 0, 0, 0}; }; bool t = false; try { testDisc(f, f.size, true, nullptr); } catch (const Error &) { t = true; } check(t, "scan: a dropout is an error, not damage"); }
  { Fake f; f.free = 3000; f.nwa = 1000; check(Disc(f).sectors == 1000, "open track: counts only recorded data"); }
  { Fake f; f.readyAnswer = sense(2, 0x30); f.waitUntilReady(); check(true, "unfinished disc that isn't 'ready' is still examined"); }
  { Fake f; f.readyAnswer = sense(2, 0x3A); bool t = false; try { f.waitUntilReady(); } catch (const Error &) { t = true; } check(t, "reports an empty drive"); }
  fprintf(stderr, failures ? "%d FAILED\n" : "all passed\n", failures);
  return failures != 0;
}
