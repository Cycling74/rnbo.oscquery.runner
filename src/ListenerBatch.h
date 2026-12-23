#pragma once

#include "ListenerSendErrors.h"
#include <ossia/network/sockets/udp_socket.hpp>
#include <sys/socket.h>
#include <cerrno>
#include <memory>
#ifdef __linux__
#include <boost/container/small_vector.hpp>
#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#endif

namespace runner::listener_udp {

// OSSIA catches writer exceptions internally and can log or retry them.
// Handle errors at the socket so every failed datagram is counted once.
struct ImmediateSocket : ossia::net::udp_send_socket {
	using udp_send_socket::udp_send_socket;
	const std::shared_ptr<ListenerSendErrors> errors = std::make_shared<ListenerSendErrors>();

	void write(const char* bytes, size_t n) noexcept {
		// Use the same native socket as sendmmsg. Constructing Asio buffers
		// here can conflict with libossia's buffer debug ABI on macOS.
		ssize_t written;
		do {
			written = ::sendto(m_socket.native_handle(), bytes, n, 0, m_endpoint.data(), m_endpoint.size());
		} while (written < 0 && errno == EINTR);
		if (written < 0)
			errors->sendFailed({errno, boost::system::system_category()});
	}
};

#ifdef __linux__
// A partial sendmmsg result commits a prefix. Never resubmit that prefix.
// If the next datagram fails, try it individually and continue with the rest.
template <typename Many, typename One>
void submit(size_t count, ListenerSendErrors& errors, Many many, One one) {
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
		else if (sent == 0 || errno != EINTR) {
			if (sent < 0)
				errors.batchFailed(errno);
			one(offset++);
		}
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
	ImmediateSocket& udp;

	void flushLocked() noexcept {
		if (!count)
			return;
		submit(
		    count, *udp.errors,
		    [&](size_t offset, size_t remaining) {
			    return ::sendmmsg(udp.m_socket.native_handle(), messages.data() + offset, remaining, 0);
		    },
		    [&](size_t i) { udp.write(data[i].data(), buffers[i].iov_len); });
		count = 0;
	}

  public:
	explicit Queue(ImmediateSocket& socket) : udp(socket) {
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
struct SendSocket : ImmediateSocket {
	using ImmediateSocket::ImmediateSocket;
	std::shared_ptr<Queue> queue = std::make_shared<Queue>(*this);
	void write(const char* bytes, size_t n) { queue->write(bytes, n); }
	~SendSocket() { queue->flush(); }
};

#endif
} // namespace runner::listener_udp
