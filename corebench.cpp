// This Source Code Form is subject to the terms of the Mozilla Public License,
// v. 2.0. If a copy of the MPL was not distributed with this file, You can
// obtain one at https://mozilla.org/MPL/2.0/.

// Measures what one more CPU-bound thread is worth on a P-core, an E-core or a
// second hardware thread, and what bulk work does to threads with deadlines.
// Reads the CPU topology, compresses generated text, prints a report. It opens
// no user files, writes no files and does not use the network.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "zlib/zlib.h"

#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#elif defined(__linux__)
#  include <fstream>
#  include <sched.h>
#  include <sys/resource.h>
#  include <sys/syscall.h>
#  include <sys/utsname.h>
#  include <time.h>
#  include <unistd.h>
#else
#  error "Only Linux and Windows can pin threads to a core."
#endif

using Clock = std::chrono::steady_clock;
static double Now() {
  return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}

struct Cpu {
  int group = 0;   // Windows processor group
  int index = 0;   // logical CPU, within the group
  int core = 0;    // same for hardware threads of one core
  int l2 = 0;      // same for CPUs that share an L2 cache
  int rank = 0;    // raw speed class, higher is faster
  char kind = 'P'; // P, E or L (low-power E)
};

// ---------------------------------------------------------------- platform

#if defined(_WIN32)

static std::string CpuName() {
  char name[256] = "unknown";
  DWORD size = sizeof(name);
  RegGetValueA(HKEY_LOCAL_MACHINE,
               "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
               "ProcessorNameString", RRF_RT_REG_SZ, nullptr, name, &size);
  return name;
}

static std::string OsName() {
  char build[32] = "?";
  DWORD size = sizeof(build);
  RegGetValueA(HKEY_LOCAL_MACHINE,
               "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
               "CurrentBuildNumber", RRF_RT_REG_SZ, nullptr, build, &size);
  return std::string("Windows build ") + build;
}

static std::vector<Cpu> Topology() {
  std::vector<Cpu> cpus;
  ULONG size = 0;
  GetSystemCpuSetInformation(nullptr, 0, &size, nullptr, 0);
  std::vector<uint8_t> sets(size);
  if (!size || !GetSystemCpuSetInformation(
                   reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(sets.data()),
                   size, &size, nullptr, 0)) {
    return cpus;
  }
  for (ULONG at = 0; at < size;) {
    auto* set = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(&sets[at]);
    if (!set->Size) break;
    at += set->Size;
    if (set->Type != CpuSetInformation) continue;
    Cpu cpu;
    cpu.group = set->CpuSet.Group;
    cpu.index = set->CpuSet.LogicalProcessorIndex;
    cpu.core = cpu.group * 256 + set->CpuSet.CoreIndex;
    cpu.rank = set->CpuSet.EfficiencyClass;
    cpu.l2 = -1;
    cpus.push_back(cpu);
  }
  DWORD length = 0;
  GetLogicalProcessorInformationEx(RelationCache, nullptr, &length);
  std::vector<uint8_t> caches(length);
  if (length &&
      GetLogicalProcessorInformationEx(
          RelationCache,
          reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
              caches.data()),
          &length)) {
    int id = 0;
    for (DWORD at = 0; at < length;) {
      auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
          &caches[at]);
      if (!info->Size) break;
      at += info->Size;
      if (info->Cache.Level != 2) continue;
      for (Cpu& cpu : cpus) {
        if (cpu.group == info->Cache.GroupMask.Group &&
            (info->Cache.GroupMask.Mask >> cpu.index & 1)) {
          cpu.l2 = id;
        }
      }
      id++;
    }
  }
  return cpus;
}

// Windows 11 can run a process without a visible window at reduced speed.
static void AskForFullSpeed() {
  PROCESS_POWER_THROTTLING_STATE state = {};
  state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
  SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state,
                        sizeof(state));
}

static bool Pin(const Cpu& cpu) {
  GROUP_AFFINITY affinity = {};
  affinity.Group = static_cast<WORD>(cpu.group);
  affinity.Mask = static_cast<KAFFINITY>(1) << cpu.index;
  return SetThreadGroupAffinity(GetCurrentThread(), &affinity, nullptr);
}

static void LowerPriority() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
}

class Ticker {
 public:
  Ticker() {
    // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, Windows 10 1803 and later.
    mTimer = CreateWaitableTimerExW(nullptr, nullptr, 0x2, TIMER_ALL_ACCESS);
    if (!mTimer) {
      fprintf(stderr, "No high-resolution timer on this Windows version.\n");
      exit(1);
    }
  }
  ~Ticker() { CloseHandle(mTimer); }
  void WaitUntil(double due) {
    double wait = due - Now();
    if (wait <= 0) return;
    LARGE_INTEGER relative;
    relative.QuadPart = -static_cast<LONGLONG>(wait * 1e7);
    SetWaitableTimer(mTimer, &relative, 0, nullptr, nullptr, FALSE);
    WaitForSingleObject(mTimer, INFINITE);
  }

 private:
  HANDLE mTimer;
};

#else

static std::string ReadLine(const std::string& path) {
  std::ifstream in(path);
  std::string line;
  std::getline(in, line);
  return line;
}

static std::string CpuName() {
  std::ifstream in("/proc/cpuinfo");
  for (std::string line; std::getline(in, line);) {
    if (!line.compare(0, 10, "model name")) {
      return line.substr(line.find(':') + 2);
    }
  }
  return "unknown";
}

static std::string OsName() {
  utsname name;
  uname(&name);
  return std::string(name.sysname) + " " + name.release;
}

// Parses a list such as "0-3,8,10-11".
static std::set<int> CpuList(const std::string& list) {
  std::set<int> cpus;
  for (const char* p = list.c_str(); *p;) {
    char* end;
    long first = strtol(p, &end, 10);
    if (end == p) break;
    long last = *end == '-' ? strtol(end + 1, &end, 10) : first;
    for (long cpu = first; cpu <= last; cpu++) cpus.insert(int(cpu));
    p = *end == ',' ? end + 1 : end;
  }
  return cpus;
}

static std::vector<Cpu> Topology() {
  std::vector<Cpu> cpus;
  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  sched_getaffinity(0, sizeof(allowed), &allowed);
  const auto pcores = CpuList(ReadLine("/sys/devices/cpu_core/cpus"));
  const auto lowpower = CpuList(ReadLine("/sys/devices/cpu_lowpower/cpus"));
  for (int i = 0; i < CPU_SETSIZE; i++) {
    if (!CPU_ISSET(i, &allowed)) continue;
    const std::string base = "/sys/devices/system/cpu/cpu" + std::to_string(i);
    Cpu cpu;
    cpu.index = i;
    cpu.core = cpu.l2 = i;
    const auto siblings = CpuList(ReadLine(base + "/topology/thread_siblings_list"));
    if (!siblings.empty()) cpu.core = *siblings.begin();
    bool hasL3 = false;
    for (int c = 0; c < 8; c++) {
      const std::string cache = base + "/cache/index" + std::to_string(c);
      const std::string level = ReadLine(cache + "/level");
      if (level == "3") hasL3 = true;
      if (level != "2") continue;
      const auto shared = CpuList(ReadLine(cache + "/shared_cpu_list"));
      if (!shared.empty()) cpu.l2 = *shared.begin();
    }
    if (!pcores.empty()) {
      // On Intel hybrids some E-cores sit outside the L3. Where every E-core
      // does, as on Lunar Lake, they simply become the only E class.
      cpu.rank = pcores.count(i) ? 2 : lowpower.count(i) || !hasL3 ? 0 : 1;
    } else {
      cpu.rank = atoi(ReadLine(base + "/cpu_capacity").c_str());
    }
    cpus.push_back(cpu);
  }
  return cpus;
}

static void AskForFullSpeed() {}

static bool Pin(const Cpu& cpu) {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu.index, &set);
  return !sched_setaffinity(0, sizeof(set), &set);
}

static void LowerPriority() {
  // One step, which is what Firefox's low thread priority does on Linux.
  setpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)), 1);
}

class Ticker {
 public:
  void WaitUntil(double due) {
    timespec ts;
    ts.tv_sec = time_t(due);
    ts.tv_nsec = long((due - double(ts.tv_sec)) * 1e9);
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
  }
};

#endif

// ---------------------------------------------------------------- workload

static const size_t kInputSize = 16 << 20;
static const size_t kChunk = 1 << 20;
static std::vector<uint8_t> gInput;
static int gLevel = 6;

static uint64_t Next(uint64_t& x) {
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  return x;
}

// The same text on every machine: made-up words, common ones far more often.
static void MakeInput() {
  uint64_t seed = 88172645463325252ull;
  std::vector<std::string> words(20000);
  for (auto& word : words) {
    for (size_t n = 2 + Next(seed) % 9; n; n--) {
      word += "etaoinshrdlucmfwypvbgkjqxz"[(Next(seed) % 26) * (Next(seed) % 26) / 26];
    }
  }
  gInput.reserve(kInputSize + 64);
  size_t column = 0;
  while (gInput.size() < kInputSize) {
    double u = double(Next(seed) % 1000000 + 1) / 1e6;
    const auto& word = words[size_t(double(words.size() - 1) * u * u * u * u)];
    gInput.insert(gInput.end(), word.begin(), word.end());
    column += word.size() + 1;
    gInput.push_back(column > 72 ? '\n' : ' ');
    if (column > 72) column = 0;
  }
  gInput.resize(kInputSize);
}

// Compresses 1 MiB chunks until told to stop, and returns the MB done.
static double Compress(size_t start, const std::function<bool()>& stop,
                       size_t* compressed = nullptr) {
  std::vector<uint8_t> out(kChunk * 2);
  size_t at = (start * kChunk) % kInputSize;
  double done = 0;
  do {
    z_stream z;
    memset(&z, 0, sizeof(z));
    deflateInit2(&z, gLevel, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
    z.next_in = &gInput[at];
    z.avail_in = kChunk;
    z.next_out = out.data();
    z.avail_out = uInt(out.size());
    deflate(&z, Z_FINISH);
    if (compressed) *compressed += z.total_out;
    deflateEnd(&z);
    done += kChunk / 1e6;
    at = (at + kChunk) % kInputSize;
  } while (!stop());
  return done;
}

static double Median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

static double gSeconds = 3;
static int gRepeats = 3;

// MB/s of one thread pinned to each of the given CPUs.
static double Throughput(const std::vector<Cpu>& cpus) {
  std::atomic<size_t> ready{0};
  std::atomic<bool> go{false};
  std::vector<double> speed(cpus.size());
  std::vector<std::thread> threads;
  for (size_t i = 0; i < cpus.size(); i++) {
    threads.emplace_back([&, i] {
      if (!Pin(cpus[i])) {
        fprintf(stderr, "Could not pin to CPU %d\n", cpus[i].index);
        exit(1);
      }
      ready++;
      while (!go) std::this_thread::yield();
      const double start = Now();
      const double mb = Compress(i, [&] { return Now() - start >= gSeconds; });
      speed[i] = mb / (Now() - start);
    });
  }
  while (ready < cpus.size()) std::this_thread::yield();
  go = true;
  for (auto& thread : threads) thread.join();
  double total = 0;
  for (double s : speed) total += s;
  return total;
}

// ---------------------------------------------------------------- deadlines

static const int kProbes = 8;
static const double kPeriod = 0.001;
static const double kWork = 0.0003;
static std::atomic<uint64_t> gSink{0};
static uint64_t gLoops = 0;

static void Spin(uint64_t loops) {
  uint64_t x = 88172645463325252ull;
  for (uint64_t i = 0; i < loops; i++) Next(x);
  gSink = x;
}

struct Deadlines {
  double missed = 0;  // percent of ticks
  double p99 = 0;     // us late to wake
  double mbps = 0;    // bulk work done meanwhile
};

// 8 threads each wake every 1 ms and compute for about 0.3 ms, as an audio or
// video pipeline might. A tick is missed if it ends after the next is due.
// Meanwhile `bulk` threads compress, pinned only if `pins` is given.
static Deadlines RunDeadlines(size_t bulk, bool low,
                              const std::vector<Cpu>* pins = nullptr) {
  std::atomic<bool> stop{false};
  std::vector<double> done(bulk);
  std::vector<std::thread> workers;
  for (size_t i = 0; i < bulk; i++) {
    workers.emplace_back([&, i] {
      if (pins) Pin((*pins)[i]);
      if (low) LowerPriority();
      const double start = Now();
      const double mb = Compress(i, [&] { return stop.load(); });
      done[i] = mb / (Now() - start);
    });
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  std::vector<std::vector<double>> late(kProbes);
  std::vector<size_t> missed(kProbes);
  std::vector<std::thread> probes;
  for (int p = 0; p < kProbes; p++) {
    late[p].reserve(size_t(gSeconds / kPeriod) + 16);
    probes.emplace_back([&, p] {
      Ticker ticker;
      const double start = Now();
      for (double due = start + kPeriod; due - start < gSeconds; due += kPeriod) {
        ticker.WaitUntil(due);
        late[p].push_back((Now() - due) * 1e6);
        Spin(gLoops);
        if (Now() > due + kPeriod) missed[p]++;
      }
    });
  }
  for (auto& probe : probes) probe.join();
  stop = true;
  for (auto& worker : workers) worker.join();

  Deadlines result;
  std::vector<double> all;
  size_t misses = 0;
  for (int p = 0; p < kProbes; p++) {
    all.insert(all.end(), late[p].begin(), late[p].end());
    misses += missed[p];
  }
  std::sort(all.begin(), all.end());
  result.missed = 100.0 * double(misses) / double(all.size());
  result.p99 = all[all.size() * 99 / 100];
  for (double mb : done) result.mbps += mb;
  return result;
}

// ---------------------------------------------------------------- report

int main(int argc, char** argv) {
  bool topologyOnly = false;
  for (int i = 1; i < argc; i++) {
    const std::string arg = argv[i];
    if (arg == "--topology") topologyOnly = true;
    else if (arg == "--quick") { gSeconds = 1; gRepeats = 1; }
    else if (arg == "--level" && i + 1 < argc) gLevel = atoi(argv[++i]);
    else {
      printf("Usage: corebench [--topology] [--quick] [--level 1-9]\n");
      return arg == "--help" ? 0 : 1;
    }
  }

  std::vector<Cpu> cpus = Topology();
  if (cpus.empty()) {
    fprintf(stderr, "Could not read the CPU topology.\n");
    return 1;
  }
  std::set<int> ranks;
  for (const Cpu& cpu : cpus) ranks.insert(cpu.rank);
  for (Cpu& cpu : cpus) {
    const auto above = std::distance(ranks.find(cpu.rank), ranks.end()) - 1;
    cpu.kind = above == 0 ? 'P' : above == 1 ? 'E' : 'L';
  }

  // First hardware thread of each core by kind, and the others.
  std::map<char, std::vector<Cpu>> cores;
  std::vector<Cpu> firsts, seconds;
  std::set<int> seen;
  for (const Cpu& cpu : cpus) {
    if (seen.insert(cpu.core).second) {
      cores[cpu.kind].push_back(cpu);
      firsts.push_back(cpu);
    } else {
      seconds.push_back(cpu);
    }
  }
  // With one kind of core, call it just that in the report.
  const bool hybrid = cores.size() > 1;
  const std::string pcore = hybrid ? "P-core" : "core";
  const auto& P = cores['P'];
  const auto& E = cores['E'];
  std::vector<Cpu> module;
  for (const Cpu& cpu : E) {
    std::vector<Cpu> same;
    for (const Cpu& other : E) if (other.l2 == cpu.l2) same.push_back(other);
    if (same.size() > module.size()) module = same;
  }

  printf("### %s\n\n", CpuName().c_str());
  printf("- %s, zlib level %d, %zu logical CPUs, %zu cores\n", OsName().c_str(),
         gLevel, cpus.size(), firsts.size());
  for (const auto& [kind, list] : cores) {
    if (list.empty()) continue;
    size_t logical = 0;
    std::set<int> l2;
    for (const Cpu& cpu : cpus) {
      if (cpu.kind == kind) { logical++; l2.insert(cpu.l2); }
    }
    printf("- %s: %zu cores, %zu logical CPUs, %zu L2 caches\n",
           kind == 'P' ? (hybrid ? "P-cores" : "One kind of core") : kind == 'E' ? "E-cores" : "Low-power E-cores",
           list.size(), logical, l2.size());
  }
  printf("\n");
  if (topologyOnly) return 0;

  // CPU 0 often handles interrupts, so avoid it where possible.
  const Cpu one = P.back();
  const Cpu two = P.size() > 1 ? P[P.size() - 2] : one;

  AskForFullSpeed();
  MakeInput();
  // Warm up, and size the probe's work on a P-core at speed.
  std::thread([&] {
    Pin(one);
    // The fastest of many short runs, so that other work can't distort it.
    const uint64_t loops = 1000000;
    double best = 1;
    for (const double start = Now(); Now() - start < 1;) {
      const double t0 = Now();
      Spin(loops);
      best = std::min(best, Now() - t0);
    }
    gLoops = uint64_t(double(loops) * kWork / best);
    size_t out = 0;
    int chunks = 0;
    Compress(0, [&] { return ++chunks == 16; }, &out);
    printf("Test data compresses to %.0f%%.\n\n", 100.0 * double(out) / kInputSize);
  }).join();

  struct Placement { std::string name; std::vector<Cpu> where; };
  std::vector<Placement> placements = {{"1 thread on a " + pcore, {one}}};
  std::vector<Cpu> pair = {one};
  for (const Cpu& cpu : seconds) {
    if (cpu.core == one.core) { pair.push_back(cpu); break; }
  }
  if (pair.size() == 2) placements.push_back({"2 threads sharing a " + pcore, pair});
  if (P.size() > 1) placements.push_back({"2 threads on 2 " + pcore + "s", {one, two}});
  if (!E.empty()) {
    placements.push_back({"1 thread on an E-core", {module[0]}});
    if (module.size() > 1) {
      placements.push_back({std::to_string(module.size()) +
                            " threads on E-cores sharing an L2", module});
    }
    placements.push_back({"All E-cores", E});
  }
  if (!cores['L'].empty()) {
    placements.push_back({"1 thread on a low-power E-core", {cores['L'][0]}});
  }
  placements.push_back({"All " + pcore + "s, 1 thread each", P});
  if (firsts.size() > P.size()) {
    placements.push_back({"All cores, 1 thread each", firsts});
  }
  if (!seconds.empty()) {
    placements.push_back({"All logical CPUs", cpus});
  }

  printf("Compression speed, threads pinned, median of %d:\n\n", gRepeats);
  printf("| Placement | Threads | MB/s | Range | Against 1 thread | Per thread |\n");
  printf("|---|---|---|---|---|---|\n");
  bool noisy = false;
  std::vector<std::vector<double>> speeds(placements.size());
  for (int r = 0; r < gRepeats; r++) {
    for (size_t i = 0; i < placements.size(); i++) {
      fprintf(stderr, "\rSpeed %zu/%zu, round %d/%d   ", i + 1,
              placements.size(), r + 1, gRepeats);
      speeds[i].push_back(Throughput(placements[i].where));
    }
  }
  const double base = Median(speeds[0]);
  for (size_t i = 0; i < placements.size(); i++) {
    const double mb = Median(speeds[i]);
    const size_t n = placements[i].where.size();
    const auto [low, high] = std::minmax_element(speeds[i].begin(), speeds[i].end());
    noisy |= *high > *low * 1.1;
    printf("| %s | %zu | %.1f | %.1f-%.1f | %.2f | %.2f |\n",
           placements[i].name.c_str(), n, mb, *low, *high, mb / base,
           mb / base / double(n));
  }

  struct Case { std::string name; size_t threads; bool low; const std::vector<Cpu>* pins; };
  std::vector<Case> cases = {{"No compression", 0, false, nullptr}};
  auto add = [&](const std::string& name, size_t n) {
    if (!n) return;
    cases.push_back({name, n, false, nullptr});
    cases.push_back({name + ", low priority", n, true, nullptr});
  };
  if (P.size() < firsts.size()) add("P-cores - 1", P.size() - 1);
  add("Physical cores - 1", firsts.size() - 1);
  if (!seconds.empty()) add("Logical CPUs - 1", cpus.size() - 1);
  if (!E.empty()) cases.push_back({"One per E-core, pinned there", E.size(), false, &E});

  printf("\nMissed deadlines: %d threads that wake every 1 ms and compute for"
         " 0.3 ms,\nwhile compression runs. Median of %d:\n\n", kProbes, gRepeats);
  printf("| Compression threads | Count | Missed | Wake-up late, p99 | MB/s |\n");
  printf("|---|---|---|---|---|\n");
  std::vector<std::vector<Deadlines>> runs(cases.size());
  for (int r = 0; r < gRepeats; r++) {
    for (size_t i = 0; i < cases.size(); i++) {
      fprintf(stderr, "\rDeadlines %zu/%zu, round %d/%d   ", i + 1, cases.size(),
              r + 1, gRepeats);
      runs[i].push_back(RunDeadlines(cases[i].threads, cases[i].low, cases[i].pins));
    }
  }
  fprintf(stderr, "\r                                   \r");
  for (size_t i = 0; i < cases.size(); i++) {
    std::vector<double> missed, p99, mbps;
    for (const auto& run : runs[i]) {
      missed.push_back(run.missed);
      p99.push_back(run.p99);
      mbps.push_back(run.mbps);
    }
    if (i == 0) noisy |= Median(missed) > 5;
    printf("| %s | %zu | %.2f%% | %.0f us | %.0f |\n", cases[i].name.c_str(),
           cases[i].threads, Median(missed), Median(p99), Median(mbps));
  }
  if (noisy) {
    printf("\n**The machine was busy or its speed varied during this run.** Please"
           " close other\nprograms, wait a few minutes after startup, and run it"
           " again.\n");
  }
  return 0;
}
