#pragma once

#include "ListenerBatch.h"
#include "ListenerProtocol.h"
#include <cstdlib>
#include <string_view>
#include <ossia/protocols/osc/osc_generic_protocol.hpp>

namespace runner::listener_udp {

template <typename Socket>
std::unique_ptr<ListenerProtocol> makeProtocol(ossia::net::network_context_ptr ctx,
                                               const ossia::net::send_socket_configuration& remote) {
	using namespace ossia::net;
	using Protocol = osc_generic_bidir_protocol<osc_protocol_server<osc_1_1_policy>, Socket, null_socket>;
	auto protocol = std::make_unique<Protocol>(ctx, remote);
	auto errors = protocol->to_client.errors;
	return std::make_unique<ListenerProtocol>(std::move(protocol), std::move(errors));
}

inline std::unique_ptr<ListenerProtocol> make(ossia::net::network_context_ptr ctx,
                                              const std::string& ip, uint16_t port) {
	using namespace ossia::net;
	send_socket_configuration remote{{ip, port}};
#ifdef __linux__
	static const bool batching = [] {
		const char* setting = std::getenv("RNBO_OSC_BATCH");
		return !setting || std::string_view(setting) != "0";
	}();
	if (batching)
		return makeProtocol<SendSocket>(ctx, remote);
#endif
	return makeProtocol<ImmediateSocket>(ctx, remote);
}

} // namespace runner::listener_udp
