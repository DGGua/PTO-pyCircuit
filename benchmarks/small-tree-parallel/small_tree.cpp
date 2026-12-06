// Small fan-out workload: N independent leaves under one splittable root.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "parallel_gfsim/SimModule.h"
#include "parallel_gfsim/SimSystem.h"

using parallel_gfsim::SimModule;
using parallel_gfsim::SimSystem;

namespace {

std::uint32_t gWork = 4096;
std::uint32_t gSkew = 4;
std::uint32_t gBank = 0;
std::uint32_t gHeavy = 0;  // first gHeavy tasks carry gSkew times the work

class Leaf final : public SimModule {
public:
    Leaf(std::string name, std::uint32_t id, std::uint32_t work)
        : SimModule(std::move(name)), work_(work), bank_(gBank)
    {
        for (std::uint32_t i = 0; i < gBank; ++i) bank_[i] = id * 2654435761u + i;
        acc_ = id;
    }
    void Build() override { SetObjectCapacity(0); }
    void Work() override
    {
        std::uint32_t a = acc_;
        std::uint32_t p = ptr_;
        const std::uint32_t words = gBank ? gBank : 1;
        for (std::uint32_t k = 0; k < work_; ++k) {
            if (gBank) {
                std::uint32_t& cell = bank_[p];
                a = (a * 1664525u + 1013904223u) ^ cell;
                cell = a;
                p = (p + 1) % words;
            } else {
                a = (a * 1664525u + 1013904223u) ^ (a >> 13);
            }
        }
        ptr_ = p;
        next_ = a;
    }
    void Xfer() override { acc_ = next_; }
    void Reset() override {}
    void ReportStat() override {}
    std::uint64_t Digest() const
    {
        std::uint64_t h = 1469598103934665603ull ^ acc_;
        for (std::uint32_t w : bank_) h = (h ^ w) * 1099511628211ull;
        return h;
    }

private:
    std::uint32_t work_;
    std::vector<std::uint32_t> bank_;
    std::uint32_t acc_ = 0, next_ = 0, ptr_ = 0;
};

class Tree final : public SimModule {
public:
    Tree(SimSystem* sys, std::uint32_t tasks) : SimModule("tree", sys)
    {
        for (std::uint32_t id = 0; id < tasks; ++id) {
            const std::uint32_t work = (id < gHeavy) ? gWork * gSkew : gWork;
            leaves_.push_back(std::make_shared<Leaf>("l" + std::to_string(id), id, work));
        }
    }
    void Build() override
    {
        SetObjectCapacity(leaves_.size());
        for (auto& leaf : leaves_) AddSubmodule(leaf);
        BuildChildren();
        BuildInnerQueues();
    }
    void Work() override { WorkChildren(); }
    void Xfer() override
    {
        AdvanceInnerQueues();
        XferChildren();
    }
    void Reset() override {}
    void ReportStat() override {}
    std::uint64_t Digest() const
    {
        std::uint64_t h = 0;
        for (const auto& leaf : leaves_) h = h * 31 + leaf->Digest();
        return h;
    }

private:
    std::vector<std::shared_ptr<Leaf>> leaves_;
};

unsigned long Arg(int argc, char** argv, const char* key, unsigned long dflt)
{
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], key) == 0) return std::strtoul(argv[i + 1], nullptr, 10);
    return dflt;
}

bool Flag(int argc, char** argv, const char* key)
{
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], key) == 0) return true;
    return false;
}

} // namespace

int main(int argc, char** argv)
{
    const std::uint32_t tasks = static_cast<std::uint32_t>(Arg(argc, argv, "--tasks", 96));
    gWork = static_cast<std::uint32_t>(Arg(argc, argv, "--work", 4096));
    gSkew = static_cast<std::uint32_t>(Arg(argc, argv, "--skew", 4));
    gBank = static_cast<std::uint32_t>(Arg(argc, argv, "--bank", 0));
    gHeavy = static_cast<std::uint32_t>(Arg(argc, argv, "--heavy", tasks));
    const std::uint64_t cycles = Arg(argc, argv, "--cycles", 50);
    const std::size_t workers = Arg(argc, argv, "--workers", 1);
    const bool dynamic = Flag(argc, argv, "--dynamic");

    SimSystem sys;
    auto tree = std::make_shared<Tree>(&sys, tasks);
    sys.AddModule(tree);
    if (workers > 1) {
        sys.SetWorkerCount(workers);
        sys.SetParallelChildren(tree.get());
        sys.SetDynamicScheduling(dynamic);
    }
    sys.Build();
    for (std::uint64_t i = 0; i < cycles / 10 + 1; ++i) sys.Step();
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint64_t i = 0; i < cycles; ++i) sys.Step();
    const auto t1 = std::chrono::steady_clock::now();
    const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / cycles;
    std::printf("tasks=%u heavy=%u work=%u skew=%u bank=%u workers=%zu sched=%s "
                "ns_per_cycle=%.1f digest=%016llx",
                tasks, gHeavy, gWork, gSkew, gBank, workers, dynamic ? "dynamic" : "static", ns,
                static_cast<unsigned long long>(tree->Digest()));
    std::putchar(10);
    return 0;
}
