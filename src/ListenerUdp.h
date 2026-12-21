#pragma once

#include "ListenerProtocol.h"
#include <ossia/protocols/osc/osc_factory.hpp>

namespace runner::listener_udp {

inline std::unique_ptr<ListenerProtocol> make(ossia::net::network_context_ptr ctx,
                                              const std::string& ip, uint16_t port) {
	using namespace ossia::net;
	send_socket_configuration remote{{ip, port}};
	using C = osc_protocol_configuration;
	return std::make_unique<ListenerProtocol>(make_osc_protocol(
	    ctx, {.mode = C::HOST,
	          .version = C::OSC1_1,
	          .framing = C::SLIP,
	          .transport = udp_configuration{{.local = std::nullopt, .remote = remote}}}));
}

} // namespace runner::listener_udp
