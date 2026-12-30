#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fastarm {

// Which forms of traces were translated from a piece of guest code. A form is named by the index of its header slot, which
// is unique until the arena is flushed. Guest code is divided into granules; each has a list of the forms that touch it.
//
// Forms are never taken out one by one: the lists of other granules keep the name of a removed form, and whoever takes
// them has to check that the form still exists. Take() consumes a list, so a node is visited at most once and a long
// list costs no more than what it took to build it.
class CodeIndex {
public:
    static constexpr unsigned kGranuleBits = 6;

    // The form contains code in this granule. All granules of a form have to be added in one go, in any order; repeated
    // ones are ignored. Cheap if the previous call was about the same page.
    void Add(std::uint32_t granule, std::uint32_t header) {
        if (const std::uint32_t page = granule >> kPageShift; page != page_) {
            const auto [found, added] = pages_.try_emplace(page, static_cast<std::uint32_t>(heads_.size()));
            if (added) heads_.resize(heads_.size() + kPageGranules);
            page_ = page;
            page_heads_ = found->second;
        }
        std::uint32_t& head = heads_[page_heads_ + (granule & (kPageGranules - 1))];
        if (head != 0 && nodes_[head - 1].header == header) return;
        nodes_.push_back({header, head});
        head = static_cast<std::uint32_t>(nodes_.size());
    }

    // Empties the lists of all granules that overlap [start, end) and calls visit(header) for their members, which may
    // repeat. Costs no more than a walk over the pages with code, however long the range is.
    template <typename Visit>
    void Take(std::uint64_t start, std::uint64_t end, Visit&& visit) {
        if (start >= end) return;
        const std::uint64_t first = start >> kGranuleBits;
        const std::uint64_t last = (end - 1) >> kGranuleBits;
        const std::uint64_t first_page = first >> kPageShift;
        const std::uint64_t last_page = last >> kPageShift;
        const auto take_page = [&](std::uint32_t page, std::uint32_t heads) {
            const std::uint64_t base = std::uint64_t{page} << kPageShift;
            const std::uint64_t stop = std::min<std::uint64_t>(last - base, kPageGranules - 1);
            for (std::uint64_t i = first > base ? first - base : 0; i <= stop; ++i) {
                for (std::uint32_t node = std::exchange(heads_[heads + i], 0); node != 0; node = nodes_[node - 1].next)
                    visit(nodes_[node - 1].header);
            }
        };
        if (last_page - first_page < pages_.size()) {
            for (std::uint64_t page = first_page; page <= last_page; ++page) {
                const auto found = pages_.find(static_cast<std::uint32_t>(page));
                if (found != pages_.end()) take_page(found->first, found->second);
            }
        } else {
            for (const auto& [page, heads] : pages_) {
                if (page >= first_page && page <= last_page) take_page(page, heads);
            }
        }
    }

    // Nodes, including those of forms that are gone.
    [[nodiscard]] std::size_t Size() const noexcept { return nodes_.size(); }

    void Clear() noexcept {
        pages_.clear();
        heads_.clear();
        nodes_.clear();
        page_ = kNoPage;
    }

private:
    static constexpr unsigned kPageShift = 12 - kGranuleBits;
    static constexpr std::uint32_t kPageGranules = 1U << kPageShift;
    static constexpr std::uint32_t kNoPage = ~0U;

    struct Node {
        std::uint32_t header;
        std::uint32_t next;  // as in heads_
    };

    std::unordered_map<std::uint32_t, std::uint32_t> pages_;  // guest page with code -> its first element of heads_
    std::vector<std::uint32_t> heads_;                        // for each granule of those pages: node + 1, or zero
    std::vector<Node> nodes_;
    std::uint32_t page_ = kNoPage;  // the last one used, and its heads
    std::uint32_t page_heads_ = 0;
};

}  // namespace fastarm
