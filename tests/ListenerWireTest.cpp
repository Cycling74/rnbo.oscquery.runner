#include <ossia/context.hpp>
#include <ossia/network/context.hpp>
#include <ossia/network/generic/generic_device.hpp>
#include <ossia/network/local/local.hpp>
#include <ossia/protocols/osc/osc_factory.hpp>
#include "ListenerUdp.h"
#include "MidiOutput.h"
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>
#include <thread>

using namespace ossia::net;
using namespace runner;
using Json = nlohmann::json;

static void check(bool ok) {
	if (!ok)
		throw std::runtime_error("listener wire check failed");
}

struct BrokenSocket : protocol_base {
	bool push_raw(const full_parameter_data&) override {
		throw boost::system::system_error(
		    boost::system::errc::make_error_code(boost::system::errc::network_unreachable));
	}
	bool push(const parameter_base&, const ossia::value&) override { return false; }
	bool pull(parameter_base&) override { return false; }
	bool observe(parameter_base&, bool) override { return false; }
	bool update(node_base&) override { return false; }
};

struct Receiver {
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	uint16_t port;
	Receiver() {
		int size = 256 * 1024;
		check(setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size)) == 0);
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t len = sizeof(addr);
		check(bind(fd, (sockaddr*)&addr, len) == 0);
		check(getsockname(fd, (sockaddr*)&addr, &len) == 0);
		port = ntohs(addr.sin_port);
	}
	~Receiver() { close(fd); }

	bool ready(int timeout = 10) {
		pollfd p{fd, POLLIN, 0};
		int n = poll(&p, 1, timeout);
		check(n >= 0);
		return n == 1;
	}
	std::string read() {
		check(ready(1000));
		char data[65536];
		auto n = recv(fd, data, sizeof(data), 0);
		check(n > 0);
		return {data, static_cast<size_t>(n)};
	}
};

int main() {
	auto ctx = create_network_context();
	auto mux = new multiplex_protocol;
	generic_device device(std::unique_ptr<protocol_base>(mux), "rnbo");
	auto makeMidi = [](generic_device& device) {
		auto node = &device.get_root_node();
		for (auto s : {"rnbo", "inst", "0", "midi", "out"})
			node = node->create_child(s);
		auto midi = node->create_parameter(ossia::val_type::LIST);
		node->set(access_mode_attribute{}, ossia::access_mode::GET);
		return midi;
	};
	auto midi = makeMidi(device);
	auto other = device.get_root_node().create_child("other")->create_parameter(ossia::val_type::INT);
	other->set_value(42);
	Receiver a, b;
	auto protocol = [&](Receiver& rx) {
		using C = osc_protocol_configuration;
		return make_osc_protocol(
		    ctx, {.mode = C::HOST,
			      .version = C::OSC1_1,
			      .framing = C::SLIP,
			      .transport = udp_configuration{
		              {.local = std::nullopt, .remote = send_socket_configuration{{"127.0.0.1", rx.port}}}}});
	};

	auto attach = [&](Receiver& rx) {
		auto listener = listener_udp::make(ctx, "127.0.0.1", rx.port);
		auto* ptr = listener.get();
		mux->expose_to(std::move(listener));
		return ptr;
	};

	// Capture the old list construction through the original OSSIA encoder.
	std::vector<std::vector<unsigned char>> events;
	for (int i = 0; i < 16; ++i) {
		auto note = static_cast<unsigned char>(60 + i);
		events.insert(events.end(),
		              {{144, note, 100}, {144, note, 100}, {248}, {192, note}, {128, note, 0}, {248}});
	}
	auto burst = [&](parameter_base* midi, bool legacy) {
		for (const auto& event : events) {
			if (legacy) {
				std::vector<ossia::value> bytes;
				for (auto c : event)
					bytes.push_back(ossia::value(static_cast<int>(c)));
				midi->push_value(bytes);
			} else {
				midi->push_value(midiOutput(event.data(), event.size()));
			}
		}
		poll_network_context(*ctx);
	};
	auto original = protocol(a);
	auto* old = original.get();
	mux->expose_to(std::move(original));
	burst(midi, true);
	std::vector<std::string> reference;
	for (size_t i = 0; i < events.size(); ++i)
		reference.push_back(a.read());
	check(!a.ready());
	Json exclude = {{"exclude", {"/rnbo/inst/*/midi/out"}}};
	mux->stop_expose_to(*old);
	auto broken = new ListenerProtocol(std::make_unique<BrokenSocket>());
	broken->publish(std::make_shared<ListenerFilter>(Json::object()));
	mux->expose_to(std::unique_ptr<protocol_base>(broken));
	auto first = attach(a);
	mux->push_raw({"/mapped", 1});
	check(!a.ready()); // staged
	first->publish(std::make_shared<ListenerFilter>(Json::object()));
	check(!mux->push_raw({"/mapped", 2}));
	check(a.read().starts_with("/mapped"));
	mux->stop_expose_to(*broken);
	auto inner = protocol(b);
	auto* origin = inner.get();
	auto second = new ListenerProtocol(std::move(inner));
	second->publish(std::make_shared<ListenerFilter>(exclude));
	mux->expose_to(std::unique_ptr<protocol_base>(second));
	burst(midi, false);
	for (auto& packet : reference)
		check(packet == a.read());
	check(!a.ready() && !b.ready());

	mux->push_raw({"/mapped", 42});
	check(a.read() == b.read());
	mux->echo_incoming_message({*mux}, *midi, midi->value());
	check(a.read() == reference.back() && !b.ready());
	mux->echo_incoming_message({*origin}, *other, 42);
	check(a.read().starts_with("/other") && !b.ready());
	second->push_bundle({midi, other});
	first->push_bundle({other});
	check(a.read() == b.read());
	second->push_raw_bundle({{"/rnbo/inst/0/midi/out", 1}, {"/mapped", 2}});
	first->push_raw_bundle({{"/mapped", 2}});
	check(a.read() == b.read());

	// Run live filter edits and simultaneous delivery on two production sockets.
	mux->stop_expose_to(*second);
	second = attach(b);
	Json only = {{"include", {"/rnbo/**", "/**/out"}}};
	auto allow = std::make_shared<ListenerFilter>(only);
	auto deny = std::make_shared<ListenerFilter>(exclude);
	second->publish(deny);
	std::thread edits([&] {
		for (int i = 0; i < 10000; ++i)
			second->publish(i % 2 ? allow : deny);
	});
	burst(midi, false);
	edits.join();
	for (auto& packet : reference)
		check(packet == a.read());
	while (b.ready())
		b.read();
	second->publish(allow);
	mux->push_raw({"/mapped", 42});
	check(a.read().starts_with("/mapped") && !b.ready());
	burst(midi, false);
	for (auto& packet : reference)
		check(packet == a.read() && packet == b.read());
	check(!a.ready() && !b.ready());
	mux->stop_expose_to(*second);
	mux->stop_expose_to(*first);
}
