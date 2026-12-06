// WSE-style node mesh on parallel_gfsim: rows run on worker threads.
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

// Per-node local SRAM; --bank overrides the default 16384 words (64 KiB).
std::uint32_t gBankWords = 16384;
// --no-noc removes inter-node queues to isolate memory-bandwidth effects.
bool gNoNoc = false;

class Node final : public SimModule {
public:
    Node(std::string name, std::uint32_t work, std::uint32_t seed)
        : SimModule(std::move(name)), work_(work), bank_(gBankWords)
    {
        for (std::uint32_t i = 0; i < gBankWords; ++i) bank_[i] = seed * 2654435761u + i;
        acc_ = seed;
    }
    void Connect(Queue* west, Queue* north, Queue* east, Queue* south)
    {
        if (west) west_ = BindInput(west);
        if (north) north_ = BindInput(north);
        if (east) east_ = BindOutput(east);
        if (south) south_ = BindOutput(south);
    }
    void Build() override { SetObjectCapacity(0); }
    void Work() override
    {
        std::uint32_t a = acc_;
        if (west_ && !west_->Empty()) a ^= west_->Read();
        if (north_ && !north_->Empty()) a += north_->Read() * 0x9e3779b1u;
        std::uint32_t p = ptr_;
        for (std::uint32_t k = 0; k < work_; ++k) {
            std::uint32_t& w = bank_[p];
            const std::uint32_t x = w * 1664525u + a + k;
            a = ((a << 5) | (a >> 27)) ^ x;
            w = x;
            p = (p + 1) & (gBankWords - 1);
        }
        ptr_ = p;
        next_ = a;
        if (east_ && !east_->Full()) east_->Write(a);
        if (south_ && !south_->Full()) south_->Write(a ^ 0x5bd1e995u);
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
    Queue* west_ = nullptr;
    Queue* north_ = nullptr;
    Queue* east_ = nullptr;
    Queue* south_ = nullptr;
};

class Row final : public SimModule {
public:
    Row(std::string name, std::size_t cols, std::uint32_t work, std::uint32_t row)
        : SimModule(std::move(name)), north_(cols, nullptr), south_(cols, nullptr), cols_(cols)
    {
        for (std::size_t c = 0; c < cols; ++c) {
            nodes_.push_back(std::make_shared<Node>("n" + std::to_string(c), work,
                                                    row * 1000u + static_cast<std::uint32_t>(c)));
        }
    }
    void Build() override
    {
        SetObjectCapacity(cols_ + (gNoNoc ? 0 : cols_ - 1));
        std::vector<Queue*> east;
        for (std::size_t c = 0; c + 1 < cols_ && !gNoNoc; ++c) {
            east.push_back(AddInnerQueue(std::make_shared<Queue>("e" + std::to_string(c))));
        }
        for (std::size_t c = 0; c < cols_; ++c) {
            nodes_[c]->Connect(c ? east[c - 1] : nullptr, north_[c],
                               c + 1 < cols_ ? east[c] : nullptr, south_[c]);
            AddSubmodule(nodes_[c]);
        }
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
    std::vector<Queue*> north_, south_;
    std::vector<std::shared_ptr<Node>> nodes_;

private:
    std::size_t cols_;
};

class Mesh final : public SimModule {
public:
    Mesh(SimSystem* sys, std::size_t rows, std::size_t cols, std::uint32_t work,
         std::uint32_t skew)
        : SimModule("mesh", sys), rows_(rows), cols_(cols)
    {
        for (std::size_t r = 0; r < rows; ++r) {
            // Odd rows carry `skew` times the work of even rows.
            const std::uint32_t rowWork = (r % 2 == 1) ? work * skew : work;
            rowMods_.push_back(std::make_shared<Row>("r" + std::to_string(r), cols, rowWork,
                                                     static_cast<std::uint32_t>(r)));
        }
    }
    void Build() override
    {
        SetObjectCapacity(rows_ + (gNoNoc ? 0 : (rows_ - 1) * cols_));
        for (std::size_t r = 0; r + 1 < rows_ && !gNoNoc; ++r) {
            for (std::size_t c = 0; c < cols_; ++c) {
                Queue* q = AddInnerQueue(std::make_shared<Queue>(
                    "s" + std::to_string(r) + "_" + std::to_string(c)));
                rowMods_[r]->south_[c] = q;
                rowMods_[r + 1]->north_[c] = q;
            }
        }
        for (auto& row : rowMods_) AddSubmodule(row);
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
        for (const auto& row : rowMods_)
            for (const auto& n : row->nodes_) h = h * 31 + n->Digest();
        return h;
    }

private:
    std::size_t rows_, cols_;
    std::vector<std::shared_ptr<Row>> rowMods_;
};
// Flat mesh: every node is a direct child of the split parent, so each node is
// one parallel task instead of one row.
class FlatMesh final : public SimModule {
public:
    FlatMesh(SimSystem* sys, std::size_t rows, std::size_t cols, std::uint32_t work,
             std::uint32_t skew)
        : SimModule("mesh", sys), rows_(rows), cols_(cols)
    {
        for (std::size_t r = 0; r < rows; ++r) {
            const std::uint32_t nodeWork = (r % 2 == 1) ? work * skew : work;
            for (std::size_t c = 0; c < cols; ++c) {
                nodes_.push_back(std::make_shared<Node>(
                    "n" + std::to_string(r) + "_" + std::to_string(c), nodeWork,
                    static_cast<std::uint32_t>(r * 1000u + c)));
            }
        }
    }
    void Build() override
    {
        const std::size_t eastCount = gNoNoc ? 0 : rows_ * (cols_ - 1);
        const std::size_t southCount = gNoNoc ? 0 : (rows_ - 1) * cols_;
        SetObjectCapacity(nodes_.size() + eastCount + southCount);
        for (std::size_t r = 0; r < rows_; ++r) {
            for (std::size_t c = 0; c + 1 < cols_ && !gNoNoc; ++c) {
                east_.push_back(AddInnerQueue(std::make_shared<Queue>(
                    "e" + std::to_string(r) + "_" + std::to_string(c))));
            }
        }
        for (std::size_t r = 0; r + 1 < rows_ && !gNoNoc; ++r) {
            for (std::size_t c = 0; c < cols_; ++c) {
                south_.push_back(AddInnerQueue(std::make_shared<Queue>(
                    "s" + std::to_string(r) + "_" + std::to_string(c))));
            }
        }
        for (std::size_t r = 0; r < rows_; ++r) {
            for (std::size_t c = 0; c < cols_; ++c) {
                Node& node = *nodes_[r * cols_ + c];
                Queue* west = (!gNoNoc && c > 0) ? east_[r * (cols_ - 1) + c - 1] : nullptr;
                Queue* east = (!gNoNoc && c + 1 < cols_) ? east_[r * (cols_ - 1) + c] : nullptr;
                Queue* north = (!gNoNoc && r > 0) ? south_[(r - 1) * cols_ + c] : nullptr;
                Queue* south = (!gNoNoc && r + 1 < rows_) ? south_[r * cols_ + c] : nullptr;
                node.Connect(west, north, east, south);
            }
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
    std::size_t rows_, cols_;
    std::vector<std::shared_ptr<Node>> nodes_;
    std::vector<Queue*> east_, south_;
};

unsigned long Arg(int argc, char** argv, const char* key, unsigned long dflt)
{
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], key) == 0) return std::strtoul(argv[i + 1], nullptr, 10);
    return dflt;
}

} // namespace

int main(int argc, char** argv)
{
    const std::size_t rows = Arg(argc, argv, "--rows", 8);
    const std::size_t cols = Arg(argc, argv, "--cols", 8);
    const auto work = static_cast<std::uint32_t>(Arg(argc, argv, "--work", 64));
    const std::uint64_t cycles = Arg(argc, argv, "--cycles", 10000);
    const std::size_t workers = Arg(argc, argv, "--workers", 1);
    const auto skew = static_cast<std::uint32_t>(Arg(argc, argv, "--skew", 1));
    gBankWords = static_cast<std::uint32_t>(Arg(argc, argv, "--bank", 16384));
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], "--no-noc") == 0) gNoNoc = true;
    bool dynamic = false;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--sched") == 0)
            dynamic = std::strcmp(argv[i + 1], "dynamic") == 0;

    bool flat = false;
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], "--flat") == 0) flat = true;

    SimSystem sys;
    std::shared_ptr<SimModule> mesh =
        flat ? std::static_pointer_cast<SimModule>(
                   std::make_shared<FlatMesh>(&sys, rows, cols, work, skew))
             : std::static_pointer_cast<SimModule>(
                   std::make_shared<Mesh>(&sys, rows, cols, work, skew));
    sys.AddModule(mesh);
    if (workers > 1) {
        sys.SetWorkerCount(workers);
        sys.SetParallelChildren(mesh.get());
        sys.SetDynamicScheduling(dynamic);
    }
    sys.Build();
    for (std::uint64_t i = 0; i < cycles / 10 + 1; ++i) sys.Step(); // warm-up
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint64_t i = 0; i < cycles; ++i) sys.Step();
    const auto t1 = std::chrono::steady_clock::now();
    const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / cycles;
    std::printf("rows=%zu cols=%zu work=%u skew=%u workers=%zu sched=%s "
                "ns_per_cycle=%.1f tasks=%s digest=%016llx",
                rows, cols, work, skew, workers, dynamic ? "dynamic" : "static", ns,
                flat ? "node" : "row",
                static_cast<unsigned long long>(
                    flat ? static_cast<FlatMesh&>(*mesh).Digest()
                         : static_cast<Mesh&>(*mesh).Digest()));
    std::putchar(10);
    return 0;
}
