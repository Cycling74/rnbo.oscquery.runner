#pragma once

#include <boost/system/error_code.hpp>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <ostream>
#include <sstream>
#include <string>

namespace runner {

// One per registration, shared by the protocol and its pending Linux writes.
// Only the controller consumes reports. Never write to stderr under a socket
// or multiplex lock.
class ListenerSendErrors {
	using Clock = std::chrono::steady_clock;
	struct Counts {
		uint64_t datagrams = 0;
		uint64_t batches = 0;
		boost::system::error_code lastSend;
		boost::system::error_code lastBatch;
	};
	mutable std::mutex mutex;
	Counts current;
	Counts reported;
	Clock::time_point nextReport{};

	Counts snapshot() const {
		std::lock_guard lock(mutex);
		return current;
	}

  public:
	void sendFailed(const boost::system::error_code& error) noexcept {
		std::lock_guard lock(mutex);
		++current.datagrams;
		current.lastSend = error;
	}

	void batchFailed(int error) noexcept {
		std::lock_guard lock(mutex);
		++current.batches;
		current.lastBatch = {error, boost::system::system_category()};
	}

	uint64_t sendFailures() const { return snapshot().datagrams; }

	void report(std::ostream& out, const std::string& destination, Clock::time_point now) {
		if (now < nextReport)
			return;
		auto counts = snapshot();
		auto failed = counts.datagrams - reported.datagrams;
		auto batches = counts.batches - reported.batches;
		if (!failed && !batches)
			return;

		std::ostringstream line;
		line << "OSC UDP listener " << destination;
		if (failed)
			line << " | failed sends=" << failed << " (total=" << counts.datagrams
			     << ") last error=" << counts.lastSend.message() << " (" << counts.lastSend.value() << ")";
		if (batches)
			line << " | sendmmsg errors=" << batches << " (individual retries attempted)"
			     << " last error=" << counts.lastBatch.message() << " (" << counts.lastBatch.value() << ")";
		line << '\n';
		out << line.str();
		reported = counts;
		nextReport = now + std::chrono::seconds(30);
	}
};

} // namespace runner
