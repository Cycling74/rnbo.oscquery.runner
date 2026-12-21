#pragma once

#ifdef __linux__
#include <ossia/network/sockets/udp_socket.hpp>
#include <boost/container/small_vector.hpp>
#include <sys/socket.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <memory>
#include <mutex>

namespace runner::listener_udp {

// A partial sendmmsg result commits a prefix. Never resubmit that prefix.
// If the next datagram fails, try it individually and continue with the rest.
template <typename Many, typename One>
void submit(size_t count, Many many, One one) {
	size_t offset = 0;
	while (offset < count) {
		auto remaining = count - offset;
		if (remaining == 1) {
			one(offset);
			return;
		}
		int sent = many(offset, remaining);
		if (sent > 0)
			offset += sent;
		else if (sent == 0 || errno != EINTR)
			one(offset++);
	}
}

class Queue;

// Only sends on the thread draining RNBO events can wait for this scope.
// Keep the pending buffers alive even if a listener is removed mid-drain.
class Drain {
	friend class Queue;
	static inline thread_local Drain* current = nullptr;
	Drain* previous = current;
	boost::container::small_vector<std::shared_ptr<Queue>, 4> pending;

  public:
	Drain() { current = this; }
	Drain(const Drain&) = delete;
	~Drain();
};

class Queue : public std::enable_shared_from_this<Queue> {
	static constexpr size_t capacity = 24;
	static constexpr size_t maxBytes = 512;
	std::array<std::array<char, maxBytes>, capacity> data;
	std::array<iovec, capacity> buffers{};
	std::array<mmsghdr, capacity> messages{};
	size_t count = 0;
	std::mutex mutex;
	ossia::net::udp_send_socket& udp;

	void flushLocked() noexcept {
		if (!count)
			return;
		submit(
		    count,
		    [&](size_t offset, size_t remaining) {
			    return ::sendmmsg(udp.m_socket.native_handle(), messages.data() + offset, remaining, 0);
		    },
		    [&](size_t i) {
			    boost::system::error_code ec;
			    udp.m_socket.send_to(boost::asio::buffer(data[i].data(), buffers[i].iov_len), udp.m_endpoint, 0, ec);
		    });
		count = 0;
	}

  public:
	explicit Queue(ossia::net::udp_send_socket& socket) : udp(socket) {
		for (size_t i = 0; i < capacity; ++i) {
			buffers[i].iov_base = data[i].data();
			auto& hdr = messages[i].msg_hdr;
			hdr.msg_iov = &buffers[i];
			hdr.msg_iovlen = 1;
			hdr.msg_name = udp.m_endpoint.data();
			hdr.msg_namelen = udp.m_endpoint.size();
		}
	}

	void flush() noexcept {
		std::lock_guard lock(mutex);
		flushLocked();
	}

	void write(const char* bytes, size_t n) {
		std::lock_guard lock(mutex);
		auto* drain = Drain::current;
		if (!drain || n > maxBytes) {
			// An immediate write (including a push on another thread) must
			// never overtake previously queued messages for this listener.
			flushLocked();
			udp.write(bytes, n);
			return;
		}
		if (!count && std::none_of(drain->pending.begin(), drain->pending.end(),
		                           [this](auto& q) { return q.get() == this; }))
			drain->pending.push_back(shared_from_this());
		std::memcpy(data[count].data(), bytes, n);
		buffers[count].iov_len = n;
		if (++count == capacity)
			flushLocked();
	}
};

inline Drain::~Drain() {
	current = previous;
	for (auto& queue : pending)
		queue->flush();
}

// OSSIA owns the socket. Flush before its destruction so a later scope
// exit sees an empty queue and never touches the retired socket.
struct SendSocket : ossia::net::udp_send_socket {
	using udp_send_socket::udp_send_socket;
	std::shared_ptr<Queue> queue = std::make_shared<Queue>(*this);
	void write(const char* bytes, size_t n) { queue->write(bytes, n); }
	~SendSocket() { queue->flush(); }
};

} // namespace runner::listener_udp
#endif
