#pragma once

#include <json/json.hpp>
#include <algorithm>
#include <array>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace runner {

// One generation per destination. Only the multiplex dispatch thread (under
// OSSIA's protocols mutex) accesses the cache.
class ListenerFilter {
	using Json = nlohmann::json;
	using Pattern = std::vector<std::string>;
	using Rules = std::vector<Pattern>;
	static constexpr size_t maxDepth = 64;
	Rules includes, excludes;
	bool includeAll;
	struct Entry {
		std::string address;
		bool accepted = false;
	};
	std::array<Entry, 256> cache;

	static Rules compile(const Json& patterns) {
		if (!patterns.is_array() || patterns.size() > 32)
			throw std::invalid_argument("expected up to 32 listener patterns per array");
		Rules result;
		for (const auto& item : patterns) {
			if (!item.is_string())
				throw std::invalid_argument("expected listener pattern string");
			std::string_view path = item.get_ref<const std::string&>();
			if (!path.starts_with('/') || path.size() > 512 || path.find('\0') != path.npos)
				throw std::invalid_argument("expected absolute listener pattern up to 512 bytes");
			auto& pattern = result.emplace_back();
			while (!path.empty()) {
				path.remove_prefix(1);
				auto part = path.substr(0, path.find('/'));
				if (part.empty() || pattern.size() == maxDepth ||
				    (part != "*" && part != "**" && part.find('*') != part.npos))
					throw std::invalid_argument("invalid listener pattern component or depth > 64");
				pattern.emplace_back(part);
				path.remove_prefix(part.size());
			}
		}
		return result;
	}

	// dp[i] matches the first i pattern components against the address so far.
	// No recursion or backtracking, even for chains of **.
	static bool matches(const Pattern& pattern, std::string_view path) {
		std::array<bool, maxDepth + 1> dp{};
		dp[0] = true;
		for (size_t i = 0; i < pattern.size(); ++i)
			dp[i + 1] = dp[i] && pattern[i] == "**";
		while (!path.empty()) {
			if (path.front() != '/')
				return false;
			path.remove_prefix(1);
			auto part = path.substr(0, path.find('/'));
			bool prev = dp[0];
			dp[0] = false;
			for (size_t i = 0; i < pattern.size(); ++i) {
				bool old = dp[i + 1];
				dp[i + 1] =
				    pattern[i] == "**" ? (dp[i] || old) : prev && (pattern[i] == "*" || pattern[i] == part);
				prev = old;
			}
			path.remove_prefix(part.size());
		}
		return dp[pattern.size()];
	}

  public:
	explicit ListenerFilter(const Json& rules) : includeAll(!rules.contains("include")) {
		if (!rules.is_object() || rules.size() != rules.count("include") + rules.count("exclude"))
			throw std::invalid_argument("invalid stored listener rules");
		if (!includeAll)
			includes = compile(rules.at("include"));
		if (rules.contains("exclude"))
			excludes = compile(rules.at("exclude"));
	}

	bool unfiltered() const { return includeAll && excludes.empty(); }

	bool accepts(std::string_view address) {
		if (unfiltered())
			return true;
		auto match = [&](const Pattern& p) { return matches(p, address); };
		auto evaluate = [&] {
			return (includeAll || std::any_of(includes.begin(), includes.end(), match)) &&
			       !std::any_of(excludes.begin(), excludes.end(), match);
		};
		if (address.empty() || address.size() > 512)
			return evaluate();
		auto& entry = cache[std::hash<std::string_view>{}(address) % cache.size()];
		if (entry.address != address) {
			entry.address = address;
			entry.accepted = evaluate();
		}
		return entry.accepted;
	}
};
} // namespace runner
