// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/utils/log/log.h"

#include <chrono>
#include <string>
#include <unordered_map>

namespace linglong::utils::perf {

class Timer
{
public:
    explicit Timer(std::string name = "")
        : name_(std::move(name))
        , start_time_(std::chrono::high_resolution_clock::now())
    {
    }

    ~Timer()
    {
        auto end_time = std::chrono::high_resolution_clock::now();
        auto duration =
          std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time_);

        if (name_.empty()) {
            LogD("[PERF] Elapsed time: {} ms", duration.count());
        } else {
            LogD("[PERF] {}: {} ms", name_, duration.count());
        }
    }

    auto elapsed() const
    {
        auto now = std::chrono::high_resolution_clock::now();
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - start_time_);
    }

private:
    std::string name_;
    std::chrono::high_resolution_clock::time_point start_time_;
};

class ScopedTimer
{
public:
    explicit ScopedTimer(const std::string &name)
        : name_(name)
        , start_time_(std::chrono::high_resolution_clock::now())
    {
    }

    ~ScopedTimer()
    {
        auto end_time = std::chrono::high_resolution_clock::now();
        auto duration =
          std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time_);

        LogD("[PERF] {}: {} ms", name_, duration.count());
    }

private:
    std::string name_;
    std::chrono::high_resolution_clock::time_point start_time_;
};

class PerformanceProfiler
{
public:
    static PerformanceProfiler &instance()
    {
        static PerformanceProfiler profiler;
        return profiler;
    }

    void startTimer(const std::string &name)
    {
        timers_[name] = std::chrono::high_resolution_clock::now();
    }

    void endTimer(const std::string &name)
    {
        auto it = timers_.find(name);
        if (it != timers_.end()) {
            auto end_time = std::chrono::high_resolution_clock::now();
            auto duration =
              std::chrono::duration_cast<std::chrono::milliseconds>(end_time - it->second);

            accumulated_times_[name] += duration.count();
            call_counts_[name]++;
            timers_.erase(it);
        }
    }

    void printReport() const
    {
        LogD("\n=== Performance Report ===");
        for (const auto &[name, total_time] : accumulated_times_) {
            auto count = call_counts_.at(name);
            auto avg_time = total_time / count;
            LogD("{}: total={} ms, calls={}, avg={} ms", name, total_time, count, avg_time);
        }
        LogD("========================\n");
    }

    void reset()
    {
        timers_.clear();
        accumulated_times_.clear();
        call_counts_.clear();
    }

private:
    PerformanceProfiler() = default;

    std::unordered_map<std::string, std::chrono::high_resolution_clock::time_point> timers_;
    std::unordered_map<std::string, uint64_t> accumulated_times_;
    std::unordered_map<std::string, uint64_t> call_counts_;
};

#define PERF_TIMER(name) linglong::utils::perf::ScopedTimer _timer(name)
#define PERF_START(name) linglong::utils::perf::PerformanceProfiler::instance().startTimer(name)
#define PERF_END(name) linglong::utils::perf::PerformanceProfiler::instance().endTimer(name)
#define PERF_REPORT() linglong::utils::perf::PerformanceProfiler::instance().printReport()

} // namespace linglong::utils::perf
