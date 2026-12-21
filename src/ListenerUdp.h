#pragma once

#include "ListenerBatch.h"
#include "ListenerProtocol.h"
#include <cstdlib>
#include <string_view>
#include <ossia/protocols/osc/osc_factory.hpp>
#ifdef __linux__
#include <ossia/protocols/osc/osc_generic_protocol.hpp>
#endif

namespace runner::listener_udp {

inline std::unique_ptr<ListenerProtocol> make(ossia::net::network_context_ptr ctx,
                                              const std::string& ip, uint16_t port) {
	using namespace ossia::net;
	send_socket_configuration remote{{ip, port}};
#ifdef __linux__
	static const bool batching = [] {
		const char* setting = std::getenv("RNBO_OSC_BATCH");
		return !setting || std::string_view(setting) != "0";
	}();
	if (batching) {
		using Protocol = osc_generic_bidir_protocol<osc_protocol_server<osc_1_1_policy>, SendSocket, null_socket>;
		return std::make_unique<ListenerProtocol>(std::make_unique<Protocol>(ctx, remote));
	}
#endif
	using C = osc_protocol_configuration;
	return std::make_unique<ListenerProtocol>(make_osc_protocol(
	    ctx, {.mode = C::HOST,
	          .version = C::OSC1_1,
	          .framing = C::SLIP,
	          .transport = udp_configuration{{.local = std::nullopt, .remote = remote}}}));
}

} // namespace runner::listener_udp
