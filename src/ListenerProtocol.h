#pragma once

#include "ListenerFilter.h"
#include "ListenerSendErrors.h"
#include <boost/system/system_error.hpp>
#include <ossia/network/base/protocol.hpp>
#include <ossia/network/base/parameter_data.hpp>
#include <ossia/network/base/parameter.hpp>
#include <ossia/network/base/node.hpp>
#include <memory>

namespace runner {

// The multiplexer owns this wrapper and serializes pushes. A new registration
// rejects all traffic until the database write succeeds.
class ListenerProtocol final : public ossia::net::protocol_base {
	using Parameter = ossia::net::parameter_base;
	using Raw = ossia::net::full_parameter_data;
	std::unique_ptr<protocol_base> udp;
	std::shared_ptr<ListenerSendErrors> errors;
	std::shared_ptr<ListenerFilter> filter;

	template <typename Send> bool transmit(Send send) {
		try {
			return send();
		} catch (const boost::system::system_error& e) {
			errors->sendFailed(e.code());
			return false;
		}
	}

	template <typename T, typename Send> bool bundle(const std::vector<T>& input, Send send) {
		auto rules = std::atomic_load(&filter);
		if (!rules)
			return send(input);
		std::vector<T> output;
		for (const auto& item : input)
			if (rules->accepts(address(item)))
				output.push_back(item);
		return output.empty() || send(output);
	}
	static const std::string& address(const Parameter* p) { return p->get_node().osc_address(); }
	static const std::string& address(const Raw& p) { return p.address; }
	bool accepts(const std::string& path) {
		auto rules = std::atomic_load(&filter);
		return !rules || rules->accepts(path);
	}

  public:
	explicit ListenerProtocol(std::unique_ptr<protocol_base> protocol,
	                          std::shared_ptr<ListenerSendErrors> failures = std::make_shared<ListenerSendErrors>())
	    : protocol_base(SupportsMultiplex), udp(std::move(protocol)), errors(std::move(failures)),
	      filter(std::make_shared<ListenerFilter>(nlohmann::json{{"include", nlohmann::json::array()}})) {
		if (!udp)
			throw std::runtime_error("failed to create OSC listener");
	}

	ListenerSendErrors& sendErrors() { return *errors; }

	void publish(std::shared_ptr<ListenerFilter> rules) noexcept {
		if (rules->unfiltered())
			rules.reset();
		std::atomic_store(&filter, std::move(rules));
	}

	bool push(const Parameter& p, const ossia::value& v) override {
		return !accepts(address(&p)) || transmit([&] { return udp->push(p, v); });
	}
	bool push(const Parameter& p, ossia::value&& v) override {
		return !accepts(address(&p)) || transmit([&] { return udp->push(p, std::move(v)); });
	}
	bool echo_incoming_message(const ossia::net::message_origin_identifier& id, const Parameter& p,
	                           const ossia::value& v) override {
		return &id.protocol == this || !accepts(address(&p)) ||
		       transmit([&] { return udp->echo_incoming_message(id, p, v); });
	}
	bool push_raw(const Raw& p) override {
		return !accepts(address(p)) || transmit([&] { return udp->push_raw(p); });
	}
	bool push_bundle(const std::vector<const Parameter*>& items) override {
		return bundle(items,
		              [&](const auto& data) { return transmit([&] { return udp->push_bundle(data); }); });
	}
	bool push_raw_bundle(const std::vector<Raw>& items) override {
		return bundle(items,
		              [&](const auto& data) { return transmit([&] { return udp->push_raw_bundle(data); }); });
	}
	void set_device(ossia::net::device_base& dev) override { udp->set_device(dev); }
	bool pull(Parameter& p) override { return udp->pull(p); }
	bool observe(Parameter& p, bool b) override { return udp->observe(p, b); }
	bool observe_quietly(Parameter& p, bool b) override { return udp->observe_quietly(p, b); }
	bool update(ossia::net::node_base& n) override { return udp->update(n); }
	void stop() override { udp->stop(); }
};
} // namespace runner
