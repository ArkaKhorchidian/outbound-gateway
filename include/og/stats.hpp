#pragma once
// Latency percentiles and table printing for benchmarks and the demo.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace og {

struct Percentiles {
  double p50 = 0, p90 = 0, p99 = 0, p999 = 0, max = 0, mean = 0;
  size_t n = 0;
};

inline Percentiles percentiles(std::vector<double> v) {
  Percentiles p;
  p.n = v.size();
  if (v.empty()) return p;
  std::sort(v.begin(), v.end());
  auto at = [&](double q) { return v[size_t(q * double(v.size() - 1) + 0.5)]; };
  double sum = 0;
  for (double x : v) sum += x;
  p.p50 = at(0.50);
  p.p90 = at(0.90);
  p.p99 = at(0.99);
  p.p999 = at(0.999);
  p.max = v.back();
  p.mean = sum / double(v.size());
  return p;
}

inline std::string fmt_ns(double ns) {
  char b[32];
  if (ns < 1000)
    snprintf(b, sizeof b, "%.0f ns", ns);
  else if (ns < 1e6)
    snprintf(b, sizeof b, "%.2f us", ns / 1e3);
  else
    snprintf(b, sizeof b, "%.2f ms", ns / 1e6);
  return b;
}

inline void print_header(const char* first = "stage") {
  printf("| %-40s | %10s | %10s | %10s | %10s | %8s |\n", first, "p50", "p99", "p99.9", "max", "n");
  printf("|------------------------------------------|-----------:|-----------:|-----------:|-----------:|---------:|\n");
}

inline void print_row(const char* name, const Percentiles& p) {
  printf("| %-40s | %10s | %10s | %10s | %10s | %8zu |\n", name, fmt_ns(p.p50).c_str(),
         fmt_ns(p.p99).c_str(), fmt_ns(p.p999).c_str(), fmt_ns(p.max).c_str(), p.n);
}

}  // namespace og
