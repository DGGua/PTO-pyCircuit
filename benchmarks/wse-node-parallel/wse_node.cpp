// WSE-spec node-level parallel benchmark: 40 nodes (5 rows x 8 cols), 64 KiB bank.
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
using parallel_gfsim::SimQueue;
using parallel_gfsim::SimSystem;
using Queue = SimQueue<std::uint32_t>;

namespace {

// WSE profile: nodes=40, bank_bytes=65536, beat_bytes=64.
constexpr std::uint32_t kRows = 5;
constexpr std::uint32_t kCols = 8;
constexpr std::uint32_t kNodes = kRows * kCols;
constexpr std::uint32_t kBankWords = 65536 / 4;  // 64 KiB as 16384 words
constexpr std::uint32_t kWordsPerBeat = 64 / 4;  // 16 words per 64-byte beat

enum class Core { Memory, Mac };

struct Config {
    Core core = Core::Memory;
    std::uint32_t work = 2048;   // memory core: read-modify-write count
    std::uint32_t mac = 16;      // mac core: NxN array
    std::uint32_t iters = 1;     // mac core: rounds per cycle
    std::uint32_t bankWords = kBankWords;
};
Config gConfig;

class Node final : public SimModule {
public:
    Node(std::string name, std::uint32_t id)
        : SimModule(std::move(name)), id_(id), bank_(gConfig.bankWords)
    {
        for (std::uint32_t i = 0; i < gConfig.bankWords; ++i)
            bank_[i] = id * 2654435761u + i * 2246822519u;
        acc_ = id;
        mask_ = 1ull << id;
    }
    void Connect(Queue* rowIn, Queue* colIn, Queue* rowOut, Queue* colOut)
    {
        if (rowIn) rowIn_ = BindInput(rowIn);
        if (colIn) colIn_ = BindInput(colIn);
        if (rowOut) rowOut_ = BindOutput(rowOut);
        if (colOut) colOut_ = BindOutput(colOut);
    }
    void Build() override { SetObjectCapacity(0); }
    void Work() override
    {
        std::uint64_t mask = mask_;
        std::uint32_t acc = acc_;
        // Collective traffic: one 64-byte beat from each neighbor is consumed.
        // One 64-byte beat per cycle; a queue allows one consume per cycle, so
        // the 16 words are folded arithmetically around the single token.
        if (rowIn_ && !rowIn_->Empty()) {
            const std::uint32_t beat = rowIn_->Read();
            for (std::uint32_t w = 0; w < kWordsPerBeat; ++w) acc += beat + w;
        }
        if (colIn_ && !colIn_->Empty()) {
            const std::uint32_t beat = colIn_->Read();
            for (std::uint32_t w = 0; w < kWordsPerBeat; ++w) acc ^= beat + w;
        }
        acc = compute(acc, mask);
        // u40 node-set maintenance, as in the machine model bitmaps.
        const std::uint32_t peer = (id_ + 1) % kNodes;
        mask |= (1ull << peer);
        mask &= ~(1ull << ((id_ + kCols) % kNodes));
        mask &= (1ull << kNodes) - 1;
        acc ^= static_cast<std::uint32_t>(__builtin_popcountll(mask));
        next_ = acc;
        nextMask_ = mask;
        if (rowOut_ && !rowOut_->Full()) rowOut_->Write(acc);
        if (colOut_ && !colOut_->Full()) colOut_->Write(acc ^ 0x5bd1e995u);
    }
    void Xfer() override
    {
        acc_ = next_;
        mask_ = nextMask_;
    }
    void Reset() override {}
    void ReportStat() override {}
    std::uint64_t Digest() const
    {
        std::uint64_t h = 1469598103934665603ull ^ acc_ ^ mask_;
        for (std::uint32_t w : bank_) h = (h ^ w) * 1099511628211ull;
        return h;
    }

private:
    std::uint32_t compute(std::uint32_t acc, std::uint64_t mask)
    {
        std::uint32_t p = ptr_;
        const std::uint32_t words = gConfig.bankWords;
        if (gConfig.core == Core::Memory) {
            for (std::uint32_t k = 0; k < gConfig.work; ++k) {
                std::uint32_t& cell = bank_[p];
                const std::uint32_t x = cell * 1664525u + acc + k;
                acc = ((acc << 5) | (acc >> 27)) ^ x;
                cell = x;
                p = (p + 1) & (words - 1);
            }
            ptr_ = p;
            return acc;
        }
        // NxN multiply-accumulate array over the local bank.
        const std::uint32_t n = gConfig.mac;
        std::uint32_t base = p;
        for (std::uint32_t round = 0; round < gConfig.iters; ++round, base = (base + n) & (words - 1)) {
            for (std::uint32_t i = 0; i < n; ++i) {
                const std::uint32_t a = bank_[(base + i) & (words - 1)];
                std::uint32_t partial = 0;
                for (std::uint32_t j = 0; j < n; ++j) {
                    const std::uint32_t b = bank_[(base + n + j) & (words - 1)];
                    partial += a * (b | 1u);
                }
                acc = ((acc << 7) | (acc >> 25)) ^ partial;
            }
            p = (p + 1) & (words - 1);
        }
        ptr_ = p;
        return acc + static_cast<std::uint32_t>(mask & 0xffffffffull);
    }

    std::uint32_t id_;
    std::vector<std::uint32_t> bank_;
    std::uint32_t acc_ = 0, next_ = 0, ptr_ = 0;
    std::uint64_t mask_ = 0, nextMask_ = 0;
    Queue* rowIn_ = nullptr;
    Queue* colIn_ = nullptr;
    Queue* rowOut_ = nullptr;
    Queue* colOut_ = nullptr;
};

class WseSpec final : public SimModule {
public:
    explicit WseSpec(SimSystem* sys) : SimModule("wse_spec_40", sys)
    {
        for (std::uint32_t id = 0; id < kNodes; ++id)
            nodes_.push_back(std::make_shared<Node>("n" + std::to_string(id), id));
    }
    void Build() override
    {
        SetObjectCapacity(kNodes + 2 * kNodes);
        for (std::uint32_t i = 0; i < kNodes; ++i) {
            row_.push_back(AddInnerQueue(std::make_shared<Queue>("row" + std::to_string(i))));
            col_.push_back(AddInnerQueue(std::make_shared<Queue>("col" + std::to_string(i))));
        }
        for (std::uint32_t id = 0; id < kNodes; ++id) {
            const std::uint32_t r = id / kCols;
            const std::uint32_t c = id % kCols;
            const std::uint32_t rowPrev = r * kCols + (c + kCols - 1) % kCols;
            const std::uint32_t colPrev = ((r + kRows - 1) % kRows) * kCols + c;
            nodes_[id]->Connect(row_[rowPrev], col_[colPrev], row_[id], col_[id]);
        }
        for (auto& node : nodes_) AddSubmodule(node);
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
        for (const auto& node : nodes_) h = h * 31 + node->Digest();
        return h;
    }

private:
    std::vector<std::shared_ptr<Node>> nodes_;
    std::vector<Queue*> row_, col_;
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
    const std::uint64_t cycles = Arg(argc, argv, "--cycles", 200);
    const std::size_t workers = Arg(argc, argv, "--workers", 1);
    gConfig.core = Arg(argc, argv, "--core", 0) == 1 ? Core::Mac : Core::Memory;
    gConfig.work = static_cast<std::uint32_t>(Arg(argc, argv, "--work", 2048));
    gConfig.mac = static_cast<std::uint32_t>(Arg(argc, argv, "--mac", 16));
    gConfig.iters = static_cast<std::uint32_t>(Arg(argc, argv, "--iters", 1));
    gConfig.bankWords = static_cast<std::uint32_t>(Arg(argc, argv, "--bank", kBankWords));
    const bool dynamic = Flag(argc, argv, "--dynamic");

    SimSystem sys;
    auto dut = std::make_shared<WseSpec>(&sys);
    sys.AddModule(dut);
    if (workers > 1) {
        sys.SetWorkerCount(workers);
        sys.SetParallelChildren(dut.get());
        sys.SetDynamicScheduling(dynamic);
    }
    sys.Build();
    for (std::uint64_t i = 0; i < cycles / 10 + 1; ++i) sys.Step();
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint64_t i = 0; i < cycles; ++i) sys.Step();
    const auto t1 = std::chrono::steady_clock::now();
    const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / cycles;
    std::printf("nodes=%u core=%s mac=%u iters=%u work=%u workers=%zu sched=%s "
                "ns_per_cycle=%.1f digest=%016llx",
                kNodes, gConfig.core == Core::Mac ? "mac" : "mem", gConfig.mac,
                gConfig.iters, gConfig.work, workers, dynamic ? "dynamic" : "static", ns,
                static_cast<unsigned long long>(dut->Digest()));
    std::putchar(10);
    return 0;
}
