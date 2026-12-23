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
#include <chrono>
#include <sstream>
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

static void testSendWarnings() {
	using namespace std::chrono_literals;
	const auto start = std::chrono::steady_clock::time_point{};
	const std::string peer = "127.0.0.1:9000";
	std::ostringstream log;
	ListenerProtocol listener(std::make_unique<BrokenSocket>());
	listener.publish(std::make_shared<ListenerFilter>(Json::object()));
	auto& errors = listener.sendErrors();
	errors.report(log, peer, start);
	check(log.str().empty());

	check(!listener.push_raw({"/first", 1}));
	errors.report(log, peer, start);
	auto first = log.str();
	check(first.find(peer) != std::string::npos && first.find("failed sends=1 (total=1)") != std::string::npos);
	check(first.find("last error=") != std::string::npos && first.find('\n') == first.size() - 1);

	for (int n = 0; n < 1000; ++n)
		check(!listener.push_raw({"/more", n}));
	check(errors.sendFailures() == 1001);
	errors.report(log, peer, start + 29s);
	check(log.str() == first);
	errors.report(log, peer, start + 30s);
	auto second = log.str();
	check(second.find("failed sends=1000 (total=1001)") != std::string::npos);
	errors.report(log, peer, start + 60s);
	check(log.str() == second); // No new failures.

	// Exercise the actual socket writer. A closed descriptor must not
	// throw into OSSIA's encoder, which could log or retry each write.
	boost::asio::io_context ctx;
	listener_udp::ImmediateSocket socket(boost::asio::ip::address_v4::loopback(), 9001, ctx);
	socket.write("a", 1);
	check(socket.errors->sendFailures() == 1);
	socket.errors->report(log, "127.0.0.1:9001", start);
	check(log.str().find("127.0.0.1:9001") != std::string::npos);
}

#ifdef __linux__
static void testBatchErrors() {
	// Partial success, interrupt, one failed datagram, successful suffix.
	std::vector<size_t> offsets, fallback;
	ListenerSendErrors errors;
	listener_udp::submit(
	    6, errors,
	    [&](size_t offset, size_t remaining) {
		    check(offset + remaining == 6);
		    offsets.push_back(offset);
		    if (offsets.size() == 1)
			    return 2;
		    if (offsets.size() == 2) {
			    errno = EINTR;
			    return -1;
		    }
		    if (offsets.size() == 3) {
			    errno = EIO;
			    return -1;
		    }
		    return static_cast<int>(remaining);
	    },
	    [&](size_t i) { fallback.push_back(i); });
	check(offsets == std::vector<size_t>({0, 2, 2, 3}) && fallback == std::vector<size_t>({2}));

	// A successful fallback is a batch error, not a failed datagram.
	std::ostringstream log;
	errors.report(log, "127.0.0.1:9000", {});
	check(errors.sendFailures() == 0);
	check(log.str().find("sendmmsg errors=1 ") != std::string::npos);
	check(log.str().find("failed sends=") == std::string::npos);

	// Both writes to a closed descriptor fail. Reopening it must allow
	// later sends without retransmitting the failed batch.
	Receiver rx;
	boost::asio::io_context ctx;
	listener_udp::ImmediateSocket socket(boost::asio::ip::address_v4::loopback(), rx.port, ctx);
	auto queue = std::make_shared<listener_udp::Queue>(socket);
	{
		listener_udp::Drain drain;
		queue->write("a", 1);
		queue->write("b", 1);
	}
	check(socket.errors->sendFailures() == 2);
	socket.connect();
	queue->write("c", 1);
	check(rx.read() == "c" && !rx.ready());
	check(socket.errors->sendFailures() == 2);
}
#endif

int main() {
	testSendWarnings();
#ifdef __linux__
	testBatchErrors();
#endif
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
#ifdef __linux__
		listener_udp::Drain drain;
#endif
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
	check(broken->sendErrors().sendFailures() == 2);
	check(first->sendErrors().sendFailures() == 0);
	mux->stop_expose_to(*broken);
	// Exercise the encoder and the actual UDP writer together. A payload
	// larger than an IPv4 datagram should fail exactly once.
	first->push_raw({"/oversize", std::string(66000, 'x')});
	check(first->sendErrors().sendFailures() == 1);
	check(!a.ready());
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
#ifdef __linux__
	try {
		listener_udp::Drain drain;
		mux->push_raw({"/start", 1});
		mux->push_raw({"/rnbo/inst/0/midi/out", 2});
		mux->push_raw({"/end", 3});
		throw std::logic_error("end drain early");
	} catch (const std::logic_error&) {
	}
	check(a.read() == b.read());
	check(a.read().starts_with("/rnbo/inst/0/midi/out"));
	check(a.read() == b.read());
	check(!a.ready() && !b.ready());
#endif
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
#ifdef __linux__
	// Check the capacity boundary, oversized direct sends, other threads
	// and removal before scope exit with the actual OSSIA sender.
	{
		listener_udp::Drain drain;
		for (int i = 0; i < 25; ++i)
			mux->push_raw({"/count", i});
		for (int i = 0; i < 24; ++i) {
			auto packet = a.read();
			check(packet.starts_with("/count") && packet.back() == i);
		}
		auto setting = std::getenv("RNBO_OSC_BATCH");
		if (!setting || std::string_view(setting) != "0")
			check(!a.ready(0));
		mux->push_raw({"/large", std::string(800, 'x')});
		auto tail = a.read();
		check(tail.starts_with("/count") && tail.back() == 24);
		auto large = a.read();
		check(large.starts_with("/large") && large.find(std::string(800, 'x')) != std::string::npos);

		mux->push_raw({"/queued", 1});
		std::thread sender([&] { mux->push_raw({"/immediate", 2}); });
		sender.join();
		check(a.read().starts_with("/queued") && a.read().starts_with("/immediate"));
		mux->push_raw({"/remove", 3});
		mux->stop_expose_to(*first);
		check(a.read().starts_with("/remove"));
	}
	check(!a.ready());
#else
	mux->stop_expose_to(*first);
#endif
}
