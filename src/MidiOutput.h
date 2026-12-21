#pragma once

#include <ossia/network/value/value.hpp>
#include <cstddef>
#include <vector>

namespace runner {
inline ossia::value midiOutput(const unsigned char* data, std::size_t size) {
	std::vector<ossia::value> bytes;
	bytes.reserve(size);
	for (std::size_t i = 0; i < size; ++i)
		bytes.emplace_back(static_cast<int>(data[i]));
	return ossia::value(std::move(bytes));
}
} // namespace runner
