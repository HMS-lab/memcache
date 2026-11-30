/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef MEMCACHE_BENCH_RANDOM_KEYS_H
#define MEMCACHE_BENCH_RANDOM_KEYS_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <random>
#include <unordered_map>
#include <vector>

namespace bench {
inline uint32_t RotateKey(uint32_t key, uint32_t keyCount, uint64_t elapsedMs, uint32_t intervalMs, uint32_t step)
{
    const uint64_t phase = (elapsedMs / intervalMs) % keyCount;
    return (key + phase * step) % keyCount;
}

class RandomKeySampler {
public:
    RandomKeySampler(uint32_t keyCount, double theta) : keyCount_(keyCount), theta_(theta) {}

    // Ranks are sampled without replacement and returned as zero-based key indices.
    template <typename Random>
    const std::vector<uint32_t> &Sample(uint32_t count, Random &rng)
    {
        keys_.clear();
        keys_.reserve(count);
        if (theta_ == 0) {
            swaps_.clear();
            for (uint32_t index = 0; index < count; ++index) {
                const auto selected = std::uniform_int_distribution<uint32_t>(index, keyCount_ - 1)(rng);
                keys_.push_back(SwappedKey(selected));
                swaps_[selected] = SwappedKey(index);
            }
            return keys_;
        }

        nodes_.clear();
        AddNode(1, keyCount_);
        while (keys_.size() < count) {
            std::size_t index = 0;
            while (nodes_[index].left != 0) {
                const auto &node = nodes_[index];
                const auto &left = nodes_[node.left];
                const double leftMass = left.first == 0 ? 0 : left.mass;
                const auto &right = nodes_[node.right];
                index = right.first == 0 || (left.first != 0 && unit_(rng) * node.mass < leftMass) ?
                    node.left : node.right;
            }
            const auto &node = nodes_[index];
            const double draw = unit_(rng) * node.mass;
            uint32_t rank = node.first;
            if (draw >= 1 && node.first < node.last) {
                // Integrate x^-theta over [first,last] and round a continuous draw up.
                // Each cell's integral bounds its right endpoint's discrete weight.
                const double shape = 1 - theta_;
                const double area = (draw - 1) / node.first;
                const double logRatio = shape == 0 ? area : std::log1p(shape * area) / shape;
                const double point = std::min<double>(node.last, node.first * std::exp(logRatio));
                rank = std::max(node.first + 1, static_cast<uint32_t>(std::ceil(point)));
                if (unit_(rng) >= std::exp(-theta_ * std::log(rank / point))) {
                    continue;
                }
            }
            keys_.push_back(rank - 1);
            if (keys_.size() < count) {
                Remove(0, rank);
            }
        }
        return keys_;
    }

private:
    struct Node {
        uint32_t low;
        uint32_t last;
        uint32_t first;
        double mass;  // Envelope mass divided by first^-theta.
        std::size_t left = 0;
        std::size_t right = 0;
    };

    uint32_t SwappedKey(uint32_t index) const
    {
        const auto found = swaps_.find(index);
        return found == swaps_.end() ? index : found->second;
    }

    std::size_t AddNode(uint32_t low, uint32_t high)
    {
        const double logRatio = std::log(static_cast<double>(high) / low);
        const double shape = 1 - theta_;
        const double integral = shape == 0 ? logRatio : std::expm1(shape * logRatio) / shape;
        nodes_.push_back({low, high, low, 1 + low * integral});
        return nodes_.size() - 1;
    }

    void Remove(std::size_t index, uint32_t rank)
    {
        const auto low = nodes_[index].low;
        const auto high = nodes_[index].last;
        if (low == high) {
            nodes_[index].first = 0;
            nodes_[index].mass = 0;
            return;
        }
        const auto middle = low + (high - low) / 2;
        if (nodes_[index].left == 0) {
            const auto left = AddNode(low, middle);
            const auto right = AddNode(middle + 1, high);
            nodes_[index].left = left;
            nodes_[index].right = right;
        }
        const auto leftIndex = nodes_[index].left;
        const auto rightIndex = nodes_[index].right;
        Remove(rank <= middle ? leftIndex : rightIndex, rank);
        auto &node = nodes_[index];
        const auto &left = nodes_[leftIndex];
        const auto &right = nodes_[rightIndex];
        node.first = left.first == 0 ? right.first : left.first;
        node.mass = left.first == 0 ? right.mass : left.mass;
        if (left.first != 0 && right.first != 0) {
            const double ratio = static_cast<double>(right.first) / left.first;
            node.mass += right.mass * std::exp(-theta_ * std::log(ratio));
        }
    }

    const uint32_t keyCount_;
    const double theta_;
    std::uniform_real_distribution<double> unit_;
    std::vector<uint32_t> keys_;
    std::vector<Node> nodes_;
    std::unordered_map<uint32_t, uint32_t> swaps_;
};
} // namespace bench

#endif
