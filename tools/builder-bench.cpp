////////////////////////////////////////////////////////////////////////////////
/// DISCLAIMER
///
/// Copyright 2014-2024 ArangoDB GmbH, Cologne, Germany
/// Copyright 2004-2014 triAGENS GmbH, Cologne, Germany
///
/// Licensed under the Business Source License 1.1 (the "License");
/// you may not use this file except in compliance with the License.
/// You may obtain a copy of the License at
///
///     https://github.com/arangodb/arangodb/blob/devel/LICENSE
///
/// Unless required by applicable law or agreed to in writing, software
/// distributed under the License is distributed on an "AS IS" BASIS,
/// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/// See the License for the specific language governing permissions and
/// limitations under the License.
///
/// Copyright holder is ArangoDB GmbH, Cologne, Germany
///
/// @author Max Neunhoeffer
/// @author Jan Steemann
////////////////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "velocypack/vpack.h"

namespace {

using arangodb::velocypack::Builder;
using arangodb::velocypack::Slice;
using arangodb::velocypack::Value;
using arangodb::velocypack::ValueLength;

enum class OutputFormat { Table, Markdown, Csv };

struct CliOptions {
  OutputFormat format = OutputFormat::Table;
  std::size_t samples = 9;
  std::size_t minMs = 50;
  std::string filter;
  bool help = false;
};

struct BenchResult {
  std::string name;
  std::size_t iters = 0;
  ValueLength bytes = 0;
  double medianUs = 0.0;
  double minUs = 0.0;
  double maxUs = 0.0;
  double mbPerSec = 0.0;
};

inline void doNotOptimize(void const* p) noexcept {
#if defined(__GNUC__) || defined(__clang__)
  asm volatile("" : : "r,m"(p) : "memory");
#else
  volatile std::uintptr_t sink = reinterpret_cast<std::uintptr_t>(p);
  (void)sink;
#endif
}

void printUsage(char const* prog) {
  std::cout << "Usage: " << prog << " [OPTIONS]\n"
            << "Standalone VelocyPack Builder micro-benchmark suite.\n\n"
            << "Options:\n"
            << "  --format=table|md|csv  Output format (default: table)\n"
            << "  --samples=N            Number of timed samples (default: 9)\n"
            << "  --min-ms=N             Minimum ms per sample (default: 50)\n"
            << "  --filter=SUBSTR        Run only matching benchmarks\n"
            << "  --help                 Show this help message and exit\n";
}

bool parsePositiveSizeT(std::string_view sv, std::size_t& out) {
  if (sv.empty()) {
    return false;
  }
  std::size_t val = 0;
  auto const* begin = sv.data();
  auto const* end = sv.data() + sv.size();
  auto const [ptr, ec] = std::from_chars(begin, end, val);
  if (ec != std::errc{} || ptr != end || val == 0) {
    return false;
  }
  out = val;
  return true;
}

bool parseArgs(int argc, char* argv[], CliOptions& opts) {
  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      opts.help = true;
      return true;
    }
    if (arg.starts_with("--format=")) {
      auto const val = arg.substr(9);
      if (val == "table") {
        opts.format = OutputFormat::Table;
      } else if (val == "md") {
        opts.format = OutputFormat::Markdown;
      } else if (val == "csv") {
        opts.format = OutputFormat::Csv;
      } else {
        std::cerr << "Invalid --format value: " << val << "\n";
        return false;
      }
    } else if (arg.starts_with("--samples=")) {
      if (!parsePositiveSizeT(arg.substr(10), opts.samples)) {
        std::cerr << "Invalid --samples value: " << arg.substr(10) << "\n";
        return false;
      }
    } else if (arg.starts_with("--min-ms=")) {
      constexpr auto kMaxMinMs = static_cast<std::size_t>(
          std::numeric_limits<int64_t>::max() / 1'000'000LL);
      if (!parsePositiveSizeT(arg.substr(9), opts.minMs) ||
          opts.minMs > kMaxMinMs) {
        std::cerr << "Invalid --min-ms value: " << arg.substr(9) << "\n";
        return false;
      }
    } else if (arg.starts_with("--filter=")) {
      opts.filter = std::string(arg.substr(9));
    } else {
      std::cerr << "Unknown option: " << arg << "\n";
      return false;
    }
  }
  return true;
}

// Deterministic fixtures ------------------------------------------------------

std::vector<int64_t> makeInt64Mixed(std::size_t count) {
  // Span SmallInt (-6..9) and 1-, 2-, 4-, and 8-byte signed widths.
  static constexpr std::array<int64_t, 11> kPattern = {
      0,
      5,
      -4,
      100,
      -100,
      25000,
      -25000,
      1000000000LL,
      -1000000000LL,
      5000000000000000000LL,
      -5000000000000000000LL,
  };
  std::vector<int64_t> out;
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    std::size_t const slot = i % kPattern.size();
    int64_t v = kPattern[slot];
    if (slot >= 3) {
      int64_t const delta = static_cast<int64_t>(i & 0x1fU);
      v += (v >= 0) ? delta : -delta;
    }
    out.push_back(v);
  }
  return out;
}

std::vector<uint64_t> makeUInt64Mixed(std::size_t count) {
  static constexpr std::array<uint64_t, 5> kPattern = {
      3ULL, 200ULL, 50000ULL, 3000000000ULL, 9000000000000000000ULL,
  };
  std::vector<uint64_t> out;
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    std::size_t const slot = i % kPattern.size();
    uint64_t v = kPattern[slot];
    if (slot >= 1) {
      v += static_cast<uint64_t>(i & 0x1fU);
    }
    out.push_back(v);
  }
  return out;
}

std::vector<double> makeDoubles(std::size_t count) {
  std::vector<double> out;
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    out.push_back(static_cast<double>(i) * 1.125 + 0.5);
  }
  return out;
}

struct MixedNumber {
  enum class Kind : uint8_t { Int64, UInt64, Double };
  Kind kind;
  int64_t i64;
  uint64_t u64;
  double dbl;
};

std::vector<MixedNumber> makeMixedNumbers(std::size_t count) {
  auto const ints = makeInt64Mixed(count);
  auto const uints = makeUInt64Mixed(count);
  auto const dbls = makeDoubles(count);
  std::vector<MixedNumber> out;
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    std::size_t const mod = i % 3;
    if (mod == 0) {
      out.push_back(MixedNumber{MixedNumber::Kind::Int64, ints[i], 0, 0.0});
    } else if (mod == 1) {
      out.push_back(MixedNumber{MixedNumber::Kind::UInt64, 0, uints[i], 0.0});
    } else {
      out.push_back(MixedNumber{MixedNumber::Kind::Double, 0, 0, dbls[i]});
    }
  }
  return out;
}

struct KeyValuePair {
  std::string key;
  int64_t value;
};

std::vector<KeyValuePair> makeObjectPairs(std::size_t count, int width,
                                          int64_t baseValue) {
  std::vector<KeyValuePair> out;
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    char buf[32];
    int const n = std::snprintf(buf, sizeof(buf), "k_%0*zu", width, i);
    std::string key(buf, static_cast<std::size_t>(n > 0 ? n : 0));
    int64_t const val = baseValue + static_cast<int64_t>(i % 10);
    out.push_back(KeyValuePair{std::move(key), val});
  }
  return out;
}

std::vector<std::string> makeVariableStrings(std::size_t count) {
  std::vector<std::string> out;
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    std::size_t const len = 8 + (i % 17);
    std::string s(len, static_cast<char>('a' + (i % 26)));
    out.push_back(std::move(s));
  }
  return out;
}

std::vector<std::string> makeLongStrings(std::size_t count, std::size_t len) {
  std::vector<std::string> out;
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    std::string s(len, static_cast<char>('A' + (i % 26)));
    out.push_back(std::move(s));
  }
  return out;
}

// Calibration & runner --------------------------------------------------------

template<typename Fn>
bool runBenchmark(std::string_view name, uint8_t expectedHead,
                  CliOptions const& opts, Fn&& fn, BenchResult& out) {
  using Clock = std::chrono::steady_clock;

  Builder builder;

  // Warmup and structural verification.
  builder.clear();
  fn(builder);
  ValueLength const outBytes = builder.size();
  if (outBytes == 0 || builder.isEmpty()) {
    std::cerr << "Benchmark '" << name << "' produced empty output.\n";
    return false;
  }
  Slice const s = builder.slice();
  if (expectedHead != 0 && s.head() != expectedHead) {
    std::cerr << "Benchmark '" << name << "' expected head 0x" << std::hex
              << static_cast<unsigned int>(expectedHead) << " but got 0x"
              << static_cast<unsigned int>(s.head()) << std::dec << ".\n";
    return false;
  }
  doNotOptimize(builder.start());

  // Calibrate iterations so each sample takes >= opts.minMs.
  auto const minNs = static_cast<int64_t>(opts.minMs) * 1'000'000LL;
  std::size_t iters = 1;
  constexpr std::size_t kMaxIters = 1ULL << 26;
  while (true) {
    auto const t0 = Clock::now();
    for (std::size_t i = 0; i < iters; ++i) {
      builder.clear();
      fn(builder);
      doNotOptimize(builder.start());
    }
    auto const elapsedNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0)
            .count();
    if (elapsedNs >= minNs || iters >= kMaxIters) {
      break;
    }
    if (elapsedNs <= 0) {
      iters = std::min(kMaxIters, iters * 16);
    } else {
      double const ratio =
          static_cast<double>(minNs) / static_cast<double>(elapsedNs);
      double const rawScaled =
          std::ceil(static_cast<double>(iters) * ratio * 1.1);
      double const clampedScaled =
          std::min(rawScaled, static_cast<double>(kMaxIters));
      auto const scaled = static_cast<std::size_t>(clampedScaled);
      std::size_t const next =
          std::max(iters * 2, std::min(scaled, iters * 16));
      iters = std::min(kMaxIters, next);
    }
  }

  // Timed samples.
  std::vector<double> sampleUs;
  sampleUs.reserve(opts.samples);
  for (std::size_t sampleIdx = 0; sampleIdx < opts.samples; ++sampleIdx) {
    auto const t0 = Clock::now();
    for (std::size_t i = 0; i < iters; ++i) {
      builder.clear();
      fn(builder);
      doNotOptimize(builder.start());
    }
    auto const elapsedNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0)
            .count();
    double const usPerOp =
        static_cast<double>(elapsedNs) / (1000.0 * static_cast<double>(iters));
    sampleUs.push_back(usPerOp);
  }

  std::sort(sampleUs.begin(), sampleUs.end());
  double const minUs = sampleUs.front();
  double const maxUs = sampleUs.back();
  std::size_t const mid = sampleUs.size() / 2;
  double const medianUs = (sampleUs.size() % 2 == 1)
                              ? sampleUs[mid]
                              : 0.5 * (sampleUs[mid - 1] + sampleUs[mid]);
  double const mbPerSec =
      (medianUs > 0.0) ? (static_cast<double>(outBytes) / medianUs) : 0.0;

  out = BenchResult{std::string(name), iters, outBytes, medianUs, minUs, maxUs,
                    mbPerSec};
  return true;
}

void printResults(std::vector<BenchResult> const& results,
                  OutputFormat format) {
  std::cout << std::fixed;
  if (format == OutputFormat::Csv) {
    std::cout << "benchmark,iters,bytes,median_us,min_us,max_us,mb_per_sec\n";
    for (auto const& r : results) {
      std::cout << r.name << ',' << r.iters << ',' << r.bytes << ','
                << std::setprecision(3) << r.medianUs << ',' << r.minUs << ','
                << r.maxUs << ',' << std::setprecision(2) << r.mbPerSec << '\n';
    }
    return;
  }

  if (format == OutputFormat::Markdown) {
    std::cout << "| benchmark | iters | bytes | median (us/op) | min (us/op) "
                 "| max (us/op) | MB/s |\n";
    std::cout << "|---|---:|---:|---:|---:|---:|---:|\n";
    for (auto const& r : results) {
      std::cout << "| " << r.name << " | " << r.iters << " | " << r.bytes
                << " | " << std::setprecision(3) << r.medianUs << " | "
                << r.minUs << " | " << r.maxUs << " | " << std::setprecision(2)
                << r.mbPerSec << " |\n";
    }
    return;
  }

  std::cout << std::left << std::setw(22) << "benchmark" << std::right
            << std::setw(8) << "iters" << std::setw(10) << "bytes"
            << std::setw(14) << "median_us" << std::setw(12) << "min_us"
            << std::setw(12) << "max_us" << std::setw(11) << "MB/s" << '\n';
  std::cout << std::string(89, '-') << '\n';
  for (auto const& r : results) {
    std::cout << std::left << std::setw(22) << r.name << std::right
              << std::setw(8) << r.iters << std::setw(10) << r.bytes
              << std::setw(14) << std::setprecision(3) << r.medianUs
              << std::setw(12) << r.minUs << std::setw(12) << r.maxUs
              << std::setw(11) << std::setprecision(2) << r.mbPerSec << '\n';
  }
}

}  // namespace

int main(int argc, char* argv[]) {
  CliOptions opts;
  if (!parseArgs(argc, argv, opts)) {
    printUsage(argv[0]);
    return 1;
  }
  if (opts.help) {
    printUsage(argv[0]);
    return 0;
  }

  auto const int64Mixed = makeInt64Mixed(10000);
  auto const uint64Mixed = makeUInt64Mixed(10000);
  auto const doubles = makeDoubles(10000);
  auto const mixedNumbers = makeMixedNumbers(10000);
  auto const obj1Byte = makeObjectPairs(20, 2, 0);
  auto const obj2Byte = makeObjectPairs(500, 3, 1000);
  auto const obj4Byte = makeObjectPairs(5000, 4, 5000000000000LL);
  auto const array4Byte = makeVariableStrings(10000);
  auto const longStrings = makeLongStrings(1000, 200);

  auto shouldRun = [&](std::string_view name) {
    return opts.filter.empty() ||
           name.find(opts.filter) != std::string_view::npos;
  };

  std::vector<BenchResult> results;
  auto record = [&](std::string_view name, uint8_t expectedHead, auto&& fn) {
    if (!shouldRun(name)) {
      return true;
    }
    BenchResult res;
    if (!runBenchmark(name, expectedHead, opts, fn, res)) {
      return false;
    }
    results.push_back(std::move(res));
    return true;
  };

  bool ok = true;
  ok = ok && record("int64_mixed_10k", 0, [&](Builder& b) {
         b.openArray();
         for (int64_t v : int64Mixed) {
           b.add(Value(v));
         }
         b.close();
       });
  ok = ok && record("uint64_mixed_10k", 0, [&](Builder& b) {
         b.openArray();
         for (uint64_t v : uint64Mixed) {
           b.add(Value(v));
         }
         b.close();
       });
  ok = ok && record("doubles_10k", 0, [&](Builder& b) {
         b.openArray();
         for (double v : doubles) {
           b.add(Value(v));
         }
         b.close();
       });
  ok = ok && record("mixed_numbers_10k", 0, [&](Builder& b) {
         b.openArray();
         for (auto const& e : mixedNumbers) {
           switch (e.kind) {
             case MixedNumber::Kind::Int64:
               b.add(Value(e.i64));
               break;
             case MixedNumber::Kind::UInt64:
               b.add(Value(e.u64));
               break;
             case MixedNumber::Kind::Double:
               b.add(Value(e.dbl));
               break;
           }
         }
         b.close();
       });
  ok = ok && record("obj_1byte_idx_20", 0x0b, [&](Builder& b) {
         b.openObject();
         for (auto const& kv : obj1Byte) {
           b.add(std::string_view(kv.key), Value(kv.value));
         }
         b.close();
       });
  ok = ok && record("obj_2byte_idx_500", 0x0c, [&](Builder& b) {
         b.openObject();
         for (auto const& kv : obj2Byte) {
           b.add(std::string_view(kv.key), Value(kv.value));
         }
         b.close();
       });
  ok = ok && record("obj_4byte_idx_5000", 0x0d, [&](Builder& b) {
         b.openObject();
         for (auto const& kv : obj4Byte) {
           b.add(std::string_view(kv.key), Value(kv.value));
         }
         b.close();
       });
  ok = ok && record("array_4byte_idx_10k", 0x08, [&](Builder& b) {
         b.openArray();
         for (auto const& s : array4Byte) {
           b.add(Value(s));
         }
         b.close();
       });
  ok = ok && record("strings_long_1k", 0, [&](Builder& b) {
         b.openArray();
         for (auto const& s : longStrings) {
           b.add(Value(s));
         }
         b.close();
       });

  if (!ok) {
    return 1;
  }

  printResults(results, opts.format);
  return 0;
}
