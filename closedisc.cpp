// closedisc - inspect, test and finalize optical discs on macOS
// SPDX-License-Identifier: GPL-2.0-only
// The finalize sequence follows growisofs (dvd+rw-tools) by Andy Polyakov.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <IOKit/scsi/SCSITaskLib.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef CLOSEDISC_VERSION
#define CLOSEDISC_VERSION "dev"
#endif

extern char **environ;
typedef std::vector<uint8_t> Bytes;
static const uint32_t kSector = 2048, kEcc = 16;  // one DVD error-correction block = 16 sectors

struct Error : std::runtime_error { using std::runtime_error::runtime_error; };

static uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint32_t le32(const uint8_t *p) { return uint32_t(p[3]) << 24 | p[2] << 16 | p[1] << 8 | p[0]; }
static double gb(uint64_t sectors) { return sectors * double(kSector) / 1e9; }

// Text on a disc is untrusted: never send control bytes to the terminal.
static std::string clean(const uint8_t *p, size_t n) {
  std::string s;
  for (size_t i = 0; i < n; i++) s += p[i] >= 32 && p[i] < 127 ? char(p[i]) : '?';
  while (!s.empty() && s.back() == ' ') s.pop_back();
  return s;
}

// ---------------------------------------------------------------- drive access

struct Result {
  enum Kind { Ok, Sense, Transport } kind;
  uint8_t key, asc, ascq;
  size_t got;  // bytes received
  bool ok() const { return kind == Ok; }
  bool busy() const { return kind == Sense && key == 2 && asc == 4; }
  bool noDisc() const { return kind == Sense && asc == 0x3A; }
  // The drive rescued the data with extra effort (sense key 1). The data is valid.
  bool recovered() const { return kind == Ok && key == 1; }
  // Healthy areas that simply aren't data: audio tracks, session gaps, unrecorded space.
  bool notData() const { return kind == Sense && (key == 8 || (key == 5 && (asc == 0x64 || asc == 0x21))); }
  bool copyProtected() const { return kind == Sense && asc == 0x6F; }
  std::string text() const {
    if (kind == Ok) return "ok";
    if (kind == Transport) return "no answer from the drive";
    char b[64];
    snprintf(b, sizeof b, "drive error %X/%02X/%02X", key, asc, ascq);
    return b;
  }
};

static unsigned (*napFor)(unsigned) = sleep;

static std::vector<io_service_t> findDrives() {
  CFMutableDictionaryRef match = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFMutableDictionaryRef props = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(props, CFSTR(kIOPropertySCSITaskDeviceCategory), CFSTR(kIOPropertySCSITaskAuthoringDevice));
  CFDictionarySetValue(match, CFSTR(kIOPropertyMatchKey), props);
  CFRelease(props);
  std::vector<io_service_t> out;
  io_iterator_t it;
  if (IOServiceGetMatchingServices(MACH_PORT_NULL, match, &it) == kIOReturnSuccess) {
    while (io_service_t s = IOIteratorNext(it)) out.push_back(s);
    IOObjectRelease(it);
  }
  return out;
}

static std::string bsdName(io_service_t service) {
  CFTypeRef v = IORegistryEntrySearchCFProperty(service, kIOServicePlane, CFSTR("BSD Name"), nullptr, kIORegistryIterateRecursively);
  char buf[64] = "";
  if (v && CFGetTypeID(v) == CFStringGetTypeID()) CFStringGetCString((CFStringRef)v, buf, sizeof buf, kCFStringEncodingUTF8);
  if (v) CFRelease(v);
  return buf;
}

// Commands sent to a drive. Tests replace run() with a simulated drive.
class Drive {
public:
  virtual ~Drive() {}
  // Runs a command with no data or with data coming from the drive. Nothing here can send data to a disc.
  virtual Result run(std::vector<uint8_t> cdb, void *buf = nullptr, size_t len = 0) = 0;

  Result ready() { return run({0, 0, 0, 0, 0, 0}); }
  Result read(uint32_t lba, uint32_t n, uint8_t *buf) {
    size_t len = size_t(n) * kSector;
    Result r = run({0x28, 0, uint8_t(lba >> 24), uint8_t(lba >> 16), uint8_t(lba >> 8), uint8_t(lba), 0, uint8_t(n >> 8), uint8_t(n), 0}, buf, len);
    if (r.ok() && r.got != len) r.kind = Result::Transport;  // a short read is not a good read
    return r;
  }
  Bytes query(std::vector<uint8_t> cdb, size_t len, size_t need, const char *what) {
    Bytes b(len);
    Result r = run(cdb, b.data(), len);
    if (!r.ok() || r.got < need) throw Error(std::string("could not read ") + what + " (" + (r.ok() ? "incomplete answer" : r.text()) + ").");
    return b;
  }
  void waitUntilReady() {
    Result r = ready();
    for (int i = 0; i < 60 && (r.kind == Result::Transport || r.busy() || r.key == 6); i++) {
      if (r.noDisc()) break;
      napFor(1);
      r = ready();
    }
    if (r.noDisc()) throw Error("there is no disc in the drive.");
    if (r.kind == Result::Transport || r.busy()) throw Error("the drive isn't responding (" + r.text() + "). Reconnect it and try again.");
    // Other answers are not fatal: a drive may call an unfinished disc unreadable here.
  }
};

// Exclusive use of a real drive. macOS remounts the disc by itself once this is released.
class HardwareDrive : public Drive {
  IOCFPlugInInterface **plugin = nullptr;
  MMCDeviceInterface **mmc = nullptr;
  SCSITaskDeviceInterface **dev = nullptr;
  bool exclusive = false;

  static void unmount(const std::string &bsd) {
    const char *argv[] = {"diskutil", "quiet", "unmountDisk", bsd.c_str(), nullptr};
    pid_t pid;
    // Failure is fine here: an unfinished disc has nothing to unmount, and a disc
    // that is still mounted makes ObtainExclusiveAccess fail below.
    if (!posix_spawn(&pid, "/usr/sbin/diskutil", nullptr, nullptr, const_cast<char **>(argv), environ)) waitpid(pid, nullptr, 0);
  }
  void release() {
    if (dev) {
      if (exclusive) (*dev)->ReleaseExclusiveAccess(dev);
      (*dev)->Release(dev);
    }
    if (mmc) (*mmc)->Release(mmc);
    if (plugin) IODestroyPlugInInterface(plugin);
  }
  void open(io_service_t service) {
    SInt32 score = 0;
    kern_return_t kr = IOCreatePlugInInterfaceForService(service, kIOMMCDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plugin, &score);
    if (kr == kIOReturnNoResources)
      throw Error("macOS refused to load its disc driver plug-in.\n"
                  "This happens when closedisc is stored inside Documents (and possibly other protected folders).\n"
                  "Copy it somewhere else, such as /usr/local/bin, and run it from there.");
    if (kr != kIOReturnSuccess) throw Error("could not open the drive. Unplug it, plug it back in and try again.");
    if ((*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kIOMMCDeviceInterfaceID), (void **)&mmc) != S_OK ||
        !(dev = (*mmc)->GetSCSITaskDeviceInterface(mmc)))
      throw Error("macOS does not allow direct access to this drive.");
    std::string bsd = bsdName(service);
    if (!bsd.empty()) unmount(bsd);
    for (int i = 0; i < 5 && !exclusive; i++) {
      if (i) napFor(1);
      exclusive = (*dev)->ObtainExclusiveAccess(dev) == kIOReturnSuccess;
    }
    if (!exclusive) throw Error("another app is using the disc or drive. Quit burning or player apps, close its windows and try again.\n"
                               "DVD Player can reopen by itself: in System Settings > CDs & DVDs, set video DVDs to Ignore.");
  }

public:
  explicit HardwareDrive(io_service_t service) {
    try { open(service); } catch (...) { release(); throw; }
  }
  ~HardwareDrive() { release(); }
  HardwareDrive(const HardwareDrive &) = delete;
  HardwareDrive &operator=(const HardwareDrive &) = delete;

  Result run(std::vector<uint8_t> cdb, void *buf, size_t len) override {
    Result r = {Result::Transport, 0, 0, 0, 0};
    SCSITaskInterface **task = (*dev)->CreateSCSITask(dev);
    if (!task) return r;
    SCSI_Sense_Data sense;
    memset(&sense, 0, sizeof sense);
    SCSITaskStatus status = kSCSITaskStatus_No_Status;
    UInt64 got = 0;
    SCSITaskSGElement range;  // field types differ between Intel and Apple Silicon
    memset(&range, 0, sizeof range);
    range.address = decltype(range.address)(uintptr_t(buf));
    range.length = decltype(range.length)(len);
    (*task)->SetCommandDescriptorBlock(task, cdb.data(), UInt8(cdb.size()));
    if (len) (*task)->SetScatterGatherEntries(task, &range, 1, len, kSCSIDataTransfer_FromTargetToInitiator);
    (*task)->SetTimeoutDuration(task, 60 * 1000);
    if ((*task)->ExecuteTaskSync(task, &sense, &status, &got) == kIOReturnSuccess) {
      const uint8_t *s = (const uint8_t *)&sense;
      if (status == kSCSITaskStatus_GOOD) r.kind = Result::Ok;
      else if (status == kSCSITaskStatus_CHECK_CONDITION) {
        uint8_t key = s[2] & 15;
        r = {key == 1 ? Result::Ok : Result::Sense, key, s[12], s[13], 0};
      }
      r.got = size_t(got);
    }
    (*task)->Release(task);
    return r;
  }
};

// ---------------------------------------------------------------- disc state

static const char *profileName(int p) {
  switch (p) {
    case 0x08: return "CD-ROM";           case 0x09: return "CD-R";
    case 0x0A: return "CD-RW";            case 0x10: return "DVD-ROM";
    case 0x11: return "DVD-R";            case 0x12: return "DVD-RAM";
    case 0x13: case 0x14: return "DVD-RW"; case 0x15: case 0x16: return "DVD-R DL";
    case 0x1A: return "DVD+RW";           case 0x1B: return "DVD+R";
    case 0x2A: return "DVD+RW DL";        case 0x2B: return "DVD+R DL";
    case 0x40: return "BD-ROM";           case 0x41: case 0x42: return "BD-R";
    case 0x43: return "BD-RE";            default: return "unknown disc type";
  }
}

struct Disc {
  int profile, status, session, sessions;         // status: 0 blank, 1 unfinished, 2 closed, 3 other
  uint32_t trackStart = 0, sectors = 0, free = 0; // sectors = recorded and addressable
  bool damaged = false, moreTracks = false;

  static Bytes track(Drive &d, int n) {
    return d.query({0x52, 1, 0, 0, uint8_t(n >> 8), uint8_t(n), 0, 0, 36, 0}, 36, 28, "the recorded track");
  }
  explicit Disc(Drive &d) {
    Bytes c = d.query({0x46, 0, 0, 0, 0, 0, 0, 0, 8, 0}, 8, 8, "the disc type");
    Bytes i = d.query({0x51, 0, 0, 0, 0, 0, 0, 0, 32, 0}, 32, 12, "the disc status");
    profile = c[6] << 8 | c[7];
    status = i[2] & 3;
    session = i[2] >> 2 & 3;
    sessions = i[4] | i[9] << 8;
    if (status == 0) return;
    if (unfinished()) {
      Bytes t = track(d, 1);
      damaged = t[5] >> 5 & 1;
      trackStart = be32(&t[8]);
      free = be32(&t[16]);
      sectors = be32(&t[24]);
      if (free) sectors = t[7] & 1 ? be32(&t[12]) - trackStart : sectors - std::min(free, sectors);
      int last = i[6] | i[11] << 8;
      for (int n = 2; n <= last && !moreTracks; n++) moreTracks = !(track(d, n)[6] & 0x40);  // 0x40 = blank
    } else {
      uint8_t cap[8];
      Result r = d.run({0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0}, cap, 8);
      if (r.ok() && r.got == 8 && be32(cap)) sectors = be32(cap) + 1;
    }
  }
  // A first session that was started but never closed.
  bool unfinished() const { return status == 1 && session == 1 && sessions == 1; }
  bool laterUnfinished() const { return status == 1 && session == 1 && sessions > 1; }
  bool closable() const { return unfinished() && profile == 0x1B && !damaged && !free && !trackStart && sectors && !moreTracks; }
  const char *state() const {
    if (status == 0) return "blank";
    if (unfinished()) return "NOT CLOSED - data was recorded but players can't read it";
    if (laterUnfinished()) return "the last session was NOT CLOSED, so newer files may be missing";
    if (status == 1) return "closed session, more can be added";
    return status == 2 ? "closed (finished)" : "rewritable";
  }
};

// ---------------------------------------------------------------- contents

struct Entry { std::string name; bool dir; uint32_t lba, size; };

struct Volume {
  bool iso = false, udf = false;
  std::string label;
  uint32_t sectors = 0;
  std::vector<Entry> root;

  static std::vector<Entry> list(Drive &d, uint32_t lba, uint32_t size, uint32_t limit) {
    std::vector<Entry> out;
    uint8_t b[kSector];
    for (uint32_t s = 0; s < size / kSector && s < 64 && lba < limit && s < limit - lba; s++) {
      if (!d.read(lba + s, 1, b).ok()) break;
      for (uint32_t o = 0; o + 34 <= kSector && b[o];) {
        uint32_t len = b[o], n = b[o + 32];
        if (len < 34 || o + len > kSector || 33 + n > len) break;
        if (!(n == 1 && b[o + 33] < 2)) {
          std::string name = clean(b + o + 33, n);
          name = name.substr(0, name.find(';'));
          out.push_back({name, (b[o + 25] & 2) != 0, le32(b + o + 2), le32(b + o + 10)});
        }
        o += len;
      }
    }
    return out;
  }
  Volume(Drive &d, const Disc &disc) {
    uint32_t base = 0;
    uint8_t toc[12], b[kSector];
    if (!disc.unfinished()) {
      Result r = d.run({0x43, 0, 1, 0, 0, 0, 0, 0, 12, 0}, toc, 12);
      if (r.ok() && r.got == 12) base = be32(toc + 8);
    }
    if (base >= disc.sectors) base = 0;
    for (uint32_t s = 16; s < 32 && base + s < disc.sectors; s++) {
      if (!d.read(base + s, 1, b).ok()) continue;
      if (!memcmp(b + 1, "NSR0", 4)) udf = true;
      if (s == 16 && !memcmp(b, "\1CD001", 6)) {
        iso = true;
        label = clean(b + 40, 32);
        sectors = le32(b + 80);
        root = list(d, le32(b + 158), le32(b + 166), disc.sectors);
      }
    }
  }
  bool has(const char *n) const {
    for (const Entry &e : root) if (e.dir && e.name == n) return true;
    return false;
  }
};

// ---------------------------------------------------------------- read testing

// Keeps the Mac awake while it exists.
struct Awake {
  IOPMAssertionID id = 0;
  Awake() { IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleSystemSleep, kIOPMAssertionLevelOn, CFSTR("closedisc is using a disc"), &id); }
  ~Awake() { if (id) IOPMAssertionRelease(id); }
};

struct Image {
  int fd;
  uint32_t sectors;
  explicit Image(const std::string &path) : fd(::open(path.c_str(), O_RDONLY)) {
    struct stat s;
    if (fd < 0 || fstat(fd, &s) || !S_ISREG(s.st_mode)) throw Error("can't open the image file " + path);
    if (!s.st_size || s.st_size % kSector || s.st_size / kSector > UINT32_MAX) throw Error(path + " doesn't look like an ISO image.");
    sectors = uint32_t(s.st_size / kSector);
  }
  ~Image() { if (fd >= 0) close(fd); }
};

struct Report {
  uint64_t tested = 0, bad = 0, locked = 0, skipped = 0, differ = 0, weak = 0;  // all but weak are in sectors
  uint64_t readable() const { return tested - bad - locked - skipped; }
  bool healthy() const { return !bad && !differ && readable(); }     // no damage found
  bool clean() const { return healthy() && !locked && !skipped; }    // and nothing left untested
};

static void testChunk(Drive &d, uint32_t lba, uint32_t n, const Image *img, uint8_t *buf, Report &r) {
  auto t0 = std::chrono::steady_clock::now();
  Result res = d.read(lba, n, buf);
  double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  if (res.kind == Result::Transport && d.ready().kind == Result::Transport)
    throw Error("the drive stopped responding. This is a connection problem, not proof of a damaged disc.\n"
                "Plug the drive directly into the Mac (no hub) and try again.");
  if (!res.ok() && n > kEcc) {  // narrow the failure down
    for (uint32_t o = 0; o < n; o += kEcc) testChunk(d, lba + o, std::min(kEcc, n - o), img, buf, r);
    return;
  }
  r.tested += n;
  if (res.copyProtected()) r.locked += n;
  else if (res.notData()) r.skipped += n;
  else if (!res.ok()) {
    r.bad += n;
    if (r.bad <= 10 * kEcc) printf("\r  unreadable at %.2f GB (%s)          \n", gb(lba), res.text().c_str());
  } else {
    if (took > 2 || res.recovered()) r.weak++;
    if (img) {
      Bytes want(size_t(n) * kSector);
      if (pread(img->fd, want.data(), want.size(), off_t(lba) * kSector) != ssize_t(want.size())) throw Error("could not read the image file.");
      if (memcmp(want.data(), buf, want.size())) {
        r.differ += n;
        if (r.differ <= 10 * kEcc) printf("\r  different from the image at %.2f GB          \n", gb(lba));
      }
    }
  }
}

static Report testDisc(Drive &d, uint32_t sectors, bool full, const Image *img) {
  const uint32_t chunk = full ? 32 : kEcc;
  const uint32_t chunks = (sectors + chunk - 1) / chunk;
  const uint32_t steps = full ? chunks : std::min<uint32_t>(chunks, 200);
  Bytes buf(chunk * kSector);
  Report r;
  int shown = -1;
  for (uint32_t i = 0; i < steps; i++) {
    uint32_t c = steps < 2 ? 0 : uint32_t(uint64_t(chunks - 1) * i / (steps - 1));
    uint32_t lba = c * chunk;
    testChunk(d, lba, std::min(chunk, sectors - lba), img, buf.data(), r);
    int pct = int(uint64_t(i + 1) * 100 / steps);
    if (pct != shown && isatty(1)) { printf("\r  %3d%%", shown = pct); fflush(stdout); }
  }
  if (isatty(1)) printf("\r      \r");
  return r;
}

static void printReport(const Report &r, bool full, bool compared) {
  printf("Tested:    %.2f GB%s\n", gb(r.tested), full ? (compared ? " (the whole image)" : " (the whole disc)") : " in spots spread across the disc");
  if (r.bad) printf("Result:    DAMAGED OR DIRTY - %.1f MB could not be read\n", gb(r.bad) * 1000);
  if (r.differ) printf("Result:    DIFFERENT - %.1f MB doesn't match the image\n", gb(r.differ) * 1000);
  if (r.clean()) printf("Result:    GOOD - everything tested was readable%s\n", compared ? " and matches the image" : "");
  else if (r.healthy()) puts("Result:    NO DAMAGE FOUND in the parts that could be tested");
  else if (!r.readable() && !r.bad) puts("Result:    COULD NOT BE TESTED");
  if (r.locked) printf("Note:      %.1f MB is copy-protected, so it could not be tested. That isn't damage.\n", gb(r.locked) * 1000);
  if (r.skipped) printf("Note:      %.1f MB isn't data (audio tracks, gaps or empty space), so it could not be tested.\n", gb(r.skipped) * 1000);
  if (r.weak) printf("Note:      %llu slow or difficult reads, which can be an early sign of wear, dirt or a weak drive\n", (unsigned long long)r.weak);
  if (r.bad) puts("Tip:       clean the disc from the centre outwards and test again. Try another drive if you can.");
  if (r.clean() && !full) puts("Tip:       this was a quick test. Add --full to read every part of the disc.");
}

// ---------------------------------------------------------------- commands

static void printDisc(const Disc &c) {
  printf("Disc:      %s\nState:     %s\n", profileName(c.profile), c.state());
  if (c.sectors) printf("Recorded:  %.2f GB\n", gb(c.sectors));
  if (c.moreTracks) puts("Note:      this unfinished disc has several tracks. Only the first is examined.");
}

static void requireData(const Disc &c) {
  if (c.status == 0) throw Error("this disc is blank.");
  if (!c.sectors) throw Error("the drive reports no readable data on this disc.");
}

static int cmdInfo(Drive &d) {
  Disc c(d);
  printDisc(c);
  if (!c.sectors) return 0;
  Volume v(d, c);
  printf("Format:    %s\n", v.iso ? (v.udf ? "ISO 9660 + UDF" : "ISO 9660") : v.udf ? "UDF" : "not recognised (audio CD, unusual format or unreadable)");
  if (!v.label.empty()) printf("Name:      %s\n", v.label.c_str());
  if (v.has("VIDEO_TS")) puts("Type:      DVD-Video (plays in a DVD player)");
  else if (v.has("BDMV")) puts("Type:      Blu-ray video");
  if (!v.root.empty()) puts("Contents:");
  for (const Entry &e : v.root) {
    if (e.dir) printf("  %s/\n", e.name.c_str());
    else printf("  %s  (%.1f MB)\n", e.name.c_str(), e.size / 1e6);
  }
  if (c.closable()) puts("\nTry \"closedisc close\" to make this disc readable.");
  return 0;
}

static int cmdTest(Drive &d, bool full, const Image *img) {
  Disc c(d);
  requireData(c);
  printDisc(c);
  if (img && img->sectors > c.sectors) {
    printf("Result:    INCOMPLETE - the image is %.2f GB but the disc only holds %.2f GB\n", gb(img->sectors), gb(c.sectors));
    return 1;
  }
  Awake awake;
  Report r = testDisc(d, img ? img->sectors : c.sectors, full, img);
  printReport(r, full, img != nullptr);
  return (img ? r.clean() : r.healthy()) ? 0 : 1;
}

// Sends CLOSE SESSION (finalize, return immediately) and waits until the disc really is closed.
static void finalize(Drive &d) {
  Result res = {Result::Transport, 0, 0, 0, 0};
  for (int tries = 0; tries < 60; tries++) {  // busy or "unit attention" means the command was not accepted
    res = d.run({0x5B, 1, 6, 0, 0, 0, 0, 0, 0, 0});
    if (!res.busy() && !(res.kind == Result::Sense && res.key == 6)) break;
    napFor(2);
  }
  if (res.kind == Result::Transport) throw Error("lost contact with the drive while closing. Reconnect it and run: closedisc info");
  if (!res.ok()) throw Error("the drive refused to close the disc (" + res.text() + ").");
  int idle = 0;  // some drives say "ready" while they are still closing
  for (int waited = 0; waited < 1800 && idle < 120; waited += 2) {
    napFor(2);
    res = d.ready();
    if (res.kind == Result::Transport) throw Error("lost contact with the drive while closing. Reconnect it and run: closedisc info");
    if (res.busy() || (!res.ok() && res.key == 6)) { idle = 0; continue; }
    if (!res.ok()) throw Error("closing failed (" + res.text() + ").");
    uint8_t info[32];
    res = d.run({0x51, 0, 0, 0, 0, 0, 0, 0, 32, 0}, info, 32);
    if (res.ok() && res.got >= 3 && (info[2] & 3) == 2) return;
    idle = res.ok() ? idle + 2 : 0;
  }
  throw Error("the drive hasn't reported the disc as closed. Wait until the drive is quiet, then run: closedisc info");
}

static int cmdClose(Drive &d, const Image *img, bool full, bool yes) {
  Disc c(d);
  printDisc(c);
  if (c.status == 0) throw Error("this disc is blank, so there is nothing to close.");
  if (c.laterUnfinished()) throw Error("closing a disc with several sessions isn't supported.");
  if (!c.unfinished()) throw Error("this disc doesn't need closing.");
  if (c.profile != 0x1B) throw Error(std::string("closing is only supported on single-layer DVD+R, not ") + profileName(c.profile) + ".");
  if (c.moreTracks) throw Error("closing a disc with several tracks isn't supported.");
  if (!c.closable()) throw Error("the recording itself stopped partway, so this disc can't be closed safely.");
  // Burners pad the end of a recording, so it may be slightly longer than the image.
  if (img && (img->sectors > c.sectors || c.sectors - img->sectors > 512))
    throw Error("the recording and the image have different lengths. Is this the right image?");
  Awake awake;
  Volume v(d, c);
  if (!v.label.empty()) printf("Name:      %s\n", v.label.c_str());
  if (!img) {
    if (!v.iso && !v.udf) throw Error("no file system was found on this disc. If you have the image it was burned from, add --iso IMAGE.iso.");
    if (v.sectors > c.sectors + 150)  // 150 = padding some tools count but don't write
      throw Error("the recording is cut off: the disc should hold more data than was recorded.");
  }
  Report r = testDisc(d, img ? img->sectors : c.sectors, full, img);
  printReport(r, full, img != nullptr);
  if (!r.clean()) throw Error("not closing the disc because the test found problems.");
  if (!img) puts("Note:      without --iso, closedisc can't confirm that the recording is complete.");
  else if (!full) puts("Note:      only samples were compared with the image. Add --full to compare all of it.");
  if (!yes) {
    char a[16] = "";
    printf("\nClosing is permanent: nothing more can be added to this disc.\nType yes to close it: ");
    fflush(stdout);
    if (!isatty(0) || !fgets(a, sizeof a, stdin) || strcmp(a, "yes\n")) { puts("\nNothing was changed."); return 1; }
  }
  for (int s : {SIGINT, SIGTERM, SIGHUP}) signal(s, SIG_IGN);
  puts("Closing. This can take several minutes. Don't touch the drive or cable.");
  fflush(stdout);
  finalize(d);
  puts("Done. The disc is closed. Eject it, put it back in and try playing it.");
  return 0;
}

static int usage(FILE *f) {
  fputs("closedisc " CLOSEDISC_VERSION " - inspect, test and finalize discs on macOS\n\n"
        "  closedisc info                 show the disc's type, state and contents\n"
        "  closedisc scan [--full]        check whether the disc is readable or damaged\n"
        "  closedisc verify IMAGE.iso     compare the whole disc with an image\n"
        "  closedisc close [--iso IMAGE.iso] [--full] [--yes]\n"
        "                                 finalize a DVD+R whose burn never finished\n"
        "  closedisc drives               list disc drives\n\n"
        "Options:\n"
        "  --drive N     use drive N from \"closedisc drives\" (default: the only drive)\n"
        "  --full        read every part of the disc (slow)\n"
        "  --iso FILE    check the disc against this image before closing it\n"
        "  --yes         close without asking\n"
        "  --help, --version\n\n"
        "The disc is unmounted while closedisc uses it. Only \"close\" changes the disc.\n"
        "Exit codes: 0 good, 1 problem found or failed, 2 wrong usage.\n", f);
  return f == stdout ? 0 : 2;
}

#ifndef CLOSEDISC_TEST
int main(int argc, char **argv) {
  std::vector<std::string> a(argv + 1, argv + argc), words;
  bool full = false, yes = false, hasIso = false;
  std::string iso;
  long pick = 0;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "--help" || a[i] == "-h") return usage(stdout);
    if (a[i] == "--version") { puts("closedisc " CLOSEDISC_VERSION); return 0; }
    if (a[i] == "--full") full = true;
    else if (a[i] == "--yes") yes = true;
    else if (a[i] == "--iso" && i + 1 < a.size()) { iso = a[++i]; hasIso = true; if (iso.empty()) { fputs("closedisc: --iso needs a file\n", stderr); return 2; } }
    else if (a[i] == "--drive" && i + 1 < a.size() && (pick = atol(a[i + 1].c_str())) > 0) i++;
    else if (a[i].compare(0, 1, "-") == 0) { fprintf(stderr, "closedisc: bad option %s\n\n", a[i].c_str()); return usage(stderr); }
    else words.push_back(a[i]);
  }
  std::string cmd = words.empty() ? "" : words[0];
  bool known = cmd == "info" || cmd == "scan" || cmd == "verify" || cmd == "close" || cmd == "drives";
  if (!known || words.size() != (cmd == "verify" ? 2 : 1) || (full && cmd != "scan" && cmd != "close") || ((yes || hasIso) && cmd != "close")) return usage(stderr);
  if (cmd == "verify") { iso = words[1]; hasIso = true; }

  try {
    std::vector<io_service_t> drives = findDrives();
    if (drives.empty()) throw Error("no disc drive found. Check the cable, or plug the drive directly into the Mac.");
    if (cmd == "drives") {
      for (size_t i = 0; i < drives.size(); i++) {
        std::string b = bsdName(drives[i]);
        printf("%zu  %s\n", i + 1, b.empty() ? "no readable disc" : ("/dev/" + b).c_str());
      }
      return 0;
    }
    if (!pick && drives.size() > 1) throw Error("there is more than one drive. Run \"closedisc drives\" and choose one with --drive N.");
    if (size_t(pick) > drives.size()) throw Error("there is no drive with that number.");
    struct Holder { Image *p = nullptr; ~Holder() { delete p; } } img;
    if (hasIso) img.p = new Image(iso);
    HardwareDrive d(drives[pick ? pick - 1 : 0]);
    d.waitUntilReady();
    if (cmd == "info") return cmdInfo(d);
    if (cmd == "close") return cmdClose(d, img.p, full, yes);
    return cmdTest(d, full || cmd == "verify", img.p);
  } catch (const std::exception &e) {
    fflush(stdout);
    fprintf(stderr, "closedisc: %s\n", e.what());
    return 1;
  }
}
#endif
