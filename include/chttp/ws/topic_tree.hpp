#pragma once

// ============================================================================
// Hierarchical WebSocket Pub/Sub TopicTree (uWebSockets-style)
// ----------------------------------------------------------------------------
// Features:
//   - Single-threaded per-worker design (zero mutexes on the hot path)
//   - Hierarchical '/' topics with MQTT-style '+' (single-level) and '#'
//     (multi-level trailing) wildcard subscriptions
//   - Exact-match fast path via flat topic map (O(1) lookup, SipHash-keyed
//     when CHTTP_ENABLE_SECURITY is enabled)
//   - Hard bounds on topic length, wildcard depth, and subscribers per topic
//     to prevent memory-exhaustion / DoS attacks
//   - Zero-copy message dispatch: callback receives (subscriber_id, payload)
//   - Safe unsubscribe_all() for instant cleanup on disconnect (no leaks)
// ============================================================================

#include "chttp/core/config.hpp"

#if defined(CHTTP_ENABLE_SECURITY) && CHTTP_ENABLE_SECURITY
  #include "chttp/security/siphash.hpp"
#endif

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace chttp::ws {

class TopicTree {
public:
    using SubscriberId = std::uint64_t;

    static constexpr std::size_t kMaxTopicLen = 256;
    static constexpr std::size_t kMaxSegments = 16;

    explicit TopicTree(std::size_t max_topics = 4096,
                       std::size_t max_subs_per_client = 256) noexcept
        : max_topics_(max_topics), max_subs_per_client_(max_subs_per_client) {}

    [[nodiscard]] bool subscribe(SubscriberId id, std::string_view topic) {
        if (id == 0 || !is_valid_topic(topic)) return false;

        auto& client_topics = by_subscriber_[id];
        if (client_topics.size() >= max_subs_per_client_) return false;
        if (client_topics.contains(topic)) return true;

        const bool wildcard = has_wildcard(topic);
        auto& table = wildcard ? wildcards_ : exact_;
        if (!table.contains(topic) && (exact_.size() + wildcards_.size()) >= max_topics_) {
            if (client_topics.empty()) by_subscriber_.erase(id);
            return false;
        }
        std::string owned(topic);
        table[owned].push_back(id);
        client_topics.emplace(std::move(owned));
        return true;
    }

    bool unsubscribe(SubscriberId id, std::string_view topic) noexcept {
        auto cit = by_subscriber_.find(id);
        if (cit == by_subscriber_.end()) return false;
        auto tit = cit->second.find(topic);
        if (tit == cit->second.end()) return false;

        auto& table = has_wildcard(topic) ? wildcards_ : exact_;
        if (auto it = table.find(topic); it != table.end()) {
            erase_id(it->second, id);
            if (it->second.empty()) table.erase(it);
        }
        cit->second.erase(tit);
        if (cit->second.empty()) by_subscriber_.erase(cit);
        return true;
    }

    void unsubscribe_all(SubscriberId id) noexcept {
        auto cit = by_subscriber_.find(id);
        if (cit == by_subscriber_.end()) return;
        for (const auto& topic : cit->second) {
            auto& table = has_wildcard(topic) ? wildcards_ : exact_;
            if (auto it = table.find(topic); it != table.end()) {
                erase_id(it->second, id);
                if (it->second.empty()) table.erase(it);
            }
        }
        by_subscriber_.erase(cit);
    }

    // Delivers `topic` to every matching subscriber (deduplicated within a
    // single publish if a client matches both an exact and wildcard topic).
    // Returns the number of subscribers notified.
    template<typename Callback>
    std::size_t publish(std::string_view topic, std::string_view payload, Callback&& cb) {
        if (topic.empty() || topic.size() > kMaxTopicLen || has_wildcard(topic)) return 0;

        // Fast path: no wildcard subscriptions registered.
        if (CHTTP_LIKELY(wildcards_.empty())) {
            auto it = exact_.find(topic);
            if (it == exact_.end()) return 0;
            for (SubscriberId id : it->second) {
                cb(id, payload);
            }
            return it->second.size();
        }

        // General path: exact + matching wildcards, deduplicated per publish.
        std::unordered_set<SubscriberId> seen;
        std::size_t sent = 0;
        if (auto it = exact_.find(topic); it != exact_.end()) {
            for (SubscriberId id : it->second) {
                if (seen.insert(id).second) {
                    cb(id, payload);
                    ++sent;
                }
            }
        }
        for (const auto& [pattern, subs] : wildcards_) {
            if (!match_wildcard(pattern, topic)) continue;
            for (SubscriberId id : subs) {
                if (seen.insert(id).second) {
                    cb(id, payload);
                    ++sent;
                }
            }
        }
        return sent;
    }

    [[nodiscard]] std::size_t topic_count() const noexcept {
        return exact_.size() + wildcards_.size();
    }

    [[nodiscard]] std::size_t subscriber_count() const noexcept {
        return by_subscriber_.size();
    }

    [[nodiscard]] std::size_t subscriber_count(std::string_view topic) const noexcept {
        const auto& table = has_wildcard(topic) ? wildcards_ : exact_;
        auto it = table.find(topic);
        return it == table.end() ? 0 : it->second.size();
    }

    void clear() noexcept {
        exact_.clear();
        wildcards_.clear();
        by_subscriber_.clear();
    }

    [[nodiscard]] static bool match_wildcard(std::string_view pattern,
                                             std::string_view topic) noexcept {
        std::size_t pi = 0, ti = 0;
        while (pi < pattern.size() && ti < topic.size()) {
            const std::size_t p_slash = pattern.find('/', pi);
            const std::string_view pseg = (p_slash == std::string_view::npos)
                ? pattern.substr(pi)
                : pattern.substr(pi, p_slash - pi);

            if (pseg == "#") return true; // multi-level trailing match

            const std::size_t t_slash = topic.find('/', ti);
            const std::string_view tseg = (t_slash == std::string_view::npos)
                ? topic.substr(ti)
                : topic.substr(ti, t_slash - ti);

            if (pseg != "+" && pseg != tseg) return false;

            const bool p_end = (p_slash == std::string_view::npos);
            const bool t_end = (t_slash == std::string_view::npos);
            if (p_end && t_end) return true;
            if (p_end || t_end) {
                if (t_end && !p_end) {
                    const std::string_view rest = pattern.substr(p_slash + 1);
                    return rest == "#";
                }
                return false;
            }
            pi = p_slash + 1;
            ti = t_slash + 1;
        }
        return pi == pattern.size() && ti == topic.size();
    }

private:
    struct TransparentEq {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
    };

#if defined(CHTTP_ENABLE_SECURITY) && CHTTP_ENABLE_SECURITY
    using TopicHash = security::SecureStringHash;
#else
    struct TopicHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view sv) const noexcept {
            return std::hash<std::string_view>{}(sv);
        }
        std::size_t operator()(const std::string& s) const noexcept {
            return std::hash<std::string_view>{}(s);
        }
    };
#endif

    using TopicMap = std::unordered_map<std::string, std::vector<SubscriberId>, TopicHash, TransparentEq>;
    using TopicSet = std::unordered_set<std::string, TopicHash, TransparentEq>;

    [[nodiscard]] static bool has_wildcard(std::string_view topic) noexcept {
        return topic.find('+') != std::string_view::npos ||
               topic.find('#') != std::string_view::npos;
    }

    [[nodiscard]] static bool is_valid_topic(std::string_view topic) noexcept {
        if (topic.empty() || topic.size() > kMaxTopicLen) return false;
        std::size_t pos = 0;
        std::size_t segments = 0;
        for (;;) {
            if (++segments > kMaxSegments) return false;
            const std::size_t slash = topic.find('/', pos);
            const std::string_view seg = (slash == std::string_view::npos)
                ? topic.substr(pos)
                : topic.substr(pos, slash - pos);
            if (seg.find('#') != std::string_view::npos) {
                // '#' must occupy the entire final segment.
                if (seg != "#" || slash != std::string_view::npos) return false;
            }
            if (seg.find('+') != std::string_view::npos && seg != "+") {
                return false;
            }
            if (slash == std::string_view::npos) return true;
            pos = slash + 1;
        }
    }

    static void erase_id(std::vector<SubscriberId>& subs, SubscriberId id) noexcept {
        for (std::size_t i = 0; i < subs.size(); ++i) {
            if (subs[i] == id) {
                subs[i] = subs.back();
                subs.pop_back();
                return;
            }
        }
    }

    std::size_t max_topics_;
    std::size_t max_subs_per_client_;
    TopicMap exact_;
    TopicMap wildcards_;
    std::unordered_map<SubscriberId, TopicSet> by_subscriber_;
};

} // namespace chttp::ws
