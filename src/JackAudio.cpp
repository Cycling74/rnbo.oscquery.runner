#include "JackAudio.h"
#include "JackAudioRecord.h"
#include "Config.h"
#include "MIDIMap.h"
#include "JackMidiPorts.h"

#include <jack/midiport.h>
#include <jack/uuid.h>
#include <jack/jslist.h>

#include <readerwriterqueue/readerwriterqueue.h>

#include <oscpack/ip/UdpSocket.h>
#include <oscpack/osc/OscOutboundPacketStream.h>

#include <ossia/network/generic/generic_device.hpp>
#include <ossia/network/generic/generic_parameter.hpp>

#include <boost/optional.hpp>
#include <boost/filesystem.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/algorithm/string/regex.hpp>
#include <boost/algorithm/string/trim.hpp>

#include <atomic>
#include <fstream>
#include <iostream>
#include <regex>
#include <string>
#include <set>

namespace fs = boost::filesystem;

using std::chrono::steady_clock;

//oscpack directly rather than an ossia osc protocol: a multiplex sub-protocol would fan *every*
//runner parameter update at jack_transport_link. It also matches jtl's own stack, which matters
//because its handlers require real OSC bools (arg->IsBool()) and oscpack emits T/F for `bool`.
//Touched only from the main thread inside processEvents. Construction can throw; Send cannot.
class JTLCommandSender {
	public:
		JTLCommandSender(const std::string& ip, int port)
			: mSocket(oscpack::IpEndpointName(ip.c_str(), port)) { }
		void send(const std::string& packet) {
			if (packet.size())
				mSocket.Send(packet.data(), packet.size());
		}
	private:
		oscpack::UdpTransmitSocket mSocket;
};

namespace {
	const auto card_poll_period = std::chrono::seconds(2);
	const auto stats_poll_period = std::chrono::seconds(2);
	const auto port_poll_timeout = std::chrono::milliseconds(20);
	const std::string persist_extra_key = "persist_extra";

	const std::string PORTGROUPKEY(JACK_METADATA_PORT_GROUP);
	//JACK's standard port ordering metadata: patchbays sort a client's ports by this value.
	const std::string ORDERKEY(JACK_METADATA_ORDER);
	const char * order_property_type = "http://www.w3.org/2001/XMLSchema#int";

	const char *  RNBO_PROP_INST_ID_KEY = "rnbo-instance-id";
	const char * rnbo_inst_id_property_type = "http://www.w3.org/2001/XMLSchema#int";
	const char *bool_property_type = "https://www.w3.org/2001/XMLSchema#boolean";

	//preventative: uuids come from the port index and the server's metadata db is only deleted on an
	//orderly shutdown -- a kill or a crash leaves it behind -- so a port we just registered may
	//arrive holding whatever the previous occupant of that index left behind
	void clear_port_properties(jack_client_t * client, jack_port_t * port) {
		if (port == nullptr)
			return;
		jack_uuid_t uuid = jack_port_uuid(port);
		if (!jack_uuid_empty(uuid))
			jack_remove_properties(client, uuid);
	}

	const std::string RNBO_GRAPH_SINK_PORTGROUP("rnbo-graph-user-sink");
	const std::string RNBO_GRAPH_SRC_PORTGROUP("rnbo-graph-user-src");
	const std::string RNBO_HIDDEN_PORTGROUP("rnbo-graph-hidden");

#ifdef __APPLE__
	const static std::string jack_driver_name = "coreaudio";
	const static std::string jack_midi_driver_name = "coremidi";
#else
	const static std::string jack_driver_name = "alsa";
	const static std::string jack_midi_driver_name;
#endif

	const boost::optional<std::string> ns("jack");
	template <typename T>
	boost::optional<T> jconfig_get(const std::string& key) {
		return config::get<T>(key, ns);
	}

	template <typename T>
	void jconfig_set(const T& v, const std::string& key) {
		return config::set<T>(v, key, ns);
	}

	//jackextra are extra args per card name that are stored in the config
	const boost::optional<std::string> extra_ns("jackextra");
	template <typename T>
	boost::optional<T> jextraconfig_get(const std::string& key) {
		return config::get<T>(key, extra_ns);
	}

	template <typename T>
	void jextraconfig_set(const T& v, const std::string& key) {
		return config::set<T>(v, key, extra_ns);
	}

	template boost::optional<int> jconfig_get(const std::string& key);
	template boost::optional<double> jconfig_get(const std::string& key);
	template boost::optional<bool> jconfig_get(const std::string& key);

	template boost::optional<std::string> jextraconfig_get(const std::string& key);

	const static std::regex alsa_card_regex(R"X(\s*(\d+)\s*\[([^\[]+?)\s*\]:\s*([^;]+?)\s*;\s*([^;]+?)\s*;)X");

	std::atomic<bool> sync_transport = true;

	const std::string bpm_property_key("http://www.x37v.info/jack/metadata/bpm");
	const char * bpm_property_type = "https://www.w3.org/2001/XMLSchema#decimal";

	const std::string linksync_property_key("http://www.x37v.info/jack/metadata/linksync");
	const char * linksync_property_type = "https://www.w3.org/2001/XMLSchema#boolean";

	const std::string linknumpeers_property_key("http://www.x37v.info/jack/metadata/linkpeers");
	const char *linknumpeers_property_type = "https://www.w3.org/2001/XMLSchema#integer";

	//Master Link on/off. Still JACK metadata: it is a cheap, occasional toggle, grouped by function
	//with the other transport/session settings above rather than with the Link Audio state.
	const std::string link_enabled_key("http://www.x37v.info/jack/metadata/link/enabled");
	const char * link_enabled_property_type = "https://www.w3.org/2001/XMLSchema#boolean";

	//jack_transport_link's OSC receive port. All the Link Audio state and every command travels over
	//that socket; this key exists only so we can find it. Because JACK wipes a client's properties
	//when it disconnects, the key disappearing and reappearing is also how we learn jtl restarted
	//and needs our listener registration again.
	const std::string osc_port_property_key("http://www.x37v.info/jack/metadata/osc-port");
	const std::string linkaudio_transport_client_name("jack-transport-link");

	//how often to re-announce ourselves to jack_transport_link (idempotent there; this is purely the
	//recovery path for a lost register datagram), and how often to look for its port key when we
	//have no endpoint at all
	const auto jtl_register_period = std::chrono::seconds(5);
	//How long a time-signature push keeps the capability alive. Three register periods: jtl
	//republishes every ~2s and re-snapshots on every register, so several chances are missed
	//before we call it gone.
	const auto jtl_timesig_capability_timeout = std::chrono::milliseconds(15000);
	const auto jtl_discover_period = std::chrono::seconds(1);

	//How long we keep reasserting a set's Link Audio connections after loading it. Long enough to
	//outlast jack_transport_link's slot churn (each structural change cycles its JACK client), short
	//enough that a slot which never appears stops costing us anything.
	const auto linkaudio_connect_retry_period = std::chrono::seconds(10);

	//How long after loading a set its slot churn is still attributed to the load rather than to the
	//user. Only a bound on the "don't mark a freshly loaded set dirty" suppression, not on applying
	//the arrangement, which keeps trying regardless.
	const auto linkaudio_apply_suppress_period = std::chrono::seconds(20);

	//Commands we send to jack_transport_link. Its imperative surface covers every writable node we
	//expose, so those stay identity-based: it lets our slot caches be a read-only mirror of jtl's
	//state. The two `set` routes are the exception, used only to restore a whole saved arrangement.
	const char * jtl_peer_name_address = "/jacklink/audio/peer-name";
	const char * jtl_latency_address = "/jacklink/audio/latency";
	const char * jtl_sync_to_incoming_address = "/jacklink/audio/sync-to-incoming";
	const char * jtl_source_add_address = "/jacklink/audio/source/add";
	const char * jtl_source_remove_address = "/jacklink/audio/source/remove";
	const char * jtl_source_reset_dropouts_address = "/jacklink/audio/source/reset-dropouts";
	const char * jtl_sources_order_address = "/jacklink/audio/sources/order";
	const char * jtl_sink_add_address = "/jacklink/audio/sink/add";
	const char * jtl_sink_remove_address = "/jacklink/audio/sink/remove";
	const char * jtl_sink_rename_address = "/jacklink/audio/sink/rename";
	const char * jtl_sinks_order_address = "/jacklink/audio/sinks/order";
	//declarative: the whole list at once, for restoring a set's arrangement in one reconcile pass
	const char * jtl_sources_set_address = "/jacklink/audio/sources/set";
	const char * jtl_sinks_set_address = "/jacklink/audio/sinks/set";
	const char * jtl_listeners_add_address = "/jacklink/listeners/add";
	const char * jtl_listeners_del_address = "/jacklink/listeners/del";
	//jtl is the sole time-signature authority; identity-based like the rest of the imperative surface
	const char * jtl_timesig_address = "/jacklink/timesig";

	//Every command we send is a handful of short strings; 4 KiB is plenty and an over-long payload
	//is dropped with a complaint rather than silently truncated.
	constexpr std::size_t jtl_encode_buffer_size = 4096;

	template <typename WriteArgs>
	std::string jtlMessage(const char * address, WriteArgs&& writeArgs) {
		thread_local std::vector<char> buffer(jtl_encode_buffer_size);
		try {
			oscpack::OutboundPacketStream p(buffer.data(), buffer.size());
			p << oscpack::BeginMessage(address);
			writeArgs(p);
			p << oscpack::EndMessage();
			return std::string(p.Data(), p.Size());
		} catch (oscpack::Exception& e) {
			std::cerr << "error encoding osc message " << address << ": " << e.what() << std::endl;
			return {};
		}
	}

	//zero or more string arguments, which covers every command but latency and sync-to-incoming
	std::string jtlStringsMessage(const char * address, const std::vector<std::string>& args) {
		return jtlMessage(address, [&args](oscpack::OutboundPacketStream& p) {
			for (auto& a: args)
				p << a;
		});
	}

	//ossia hands back whatever type the sender actually used -- the runner panel sends Int32, while
	//a hand-rolled oscsend may well send a float -- and get<T>() is strict: asking an INT-typed
	//value for a float throws. Read through the type instead of guessing it.
	bool ossiaValueToDouble(const ossia::value& v, double& out) {
		switch (v.get_type()) {
			case ossia::val_type::INT:   out = static_cast<double>(v.get<int>());   return true;
			case ossia::val_type::FLOAT: out = static_cast<double>(v.get<float>()); return true;
			default: return false;
		}
	}

	//jack_transport_link's accepted range for /jacklink/timesig: beats_per_bar is an integer 1..64,
	//beat_type is an integer power of two 1..32. beats_per_bar counts notes of beat_type (so 6/8 is
	//six eighth notes); out params are only written when the pair validates.
	bool validJTLTimeSig(double numerator, double denominator, int32_t& beatsPerBar, int32_t& beatType) {
		if (!(numerator >= 1.0 && numerator <= 64.0) || std::trunc(numerator) != numerator)
			return false;
		if (!(denominator >= 1.0 && denominator <= 32.0) || std::trunc(denominator) != denominator)
			return false;
		int32_t bt = static_cast<int32_t>(denominator);
		if ((bt & (bt - 1)) != 0) //power of two
			return false;
		beatsPerBar = static_cast<int32_t>(numerator);
		beatType = bt;
		return true;
	}

	static int processJackProcess(jack_nframes_t nframes, void *arg) {
		reinterpret_cast<ProcessAudioJack *>(arg)->process(nframes);
		return 0;
	}

	static void processJackPortRenamed(jack_port_id_t port, const char *old_name, const char *new_name, void *arg) {
		reinterpret_cast<ProcessAudioJack *>(arg)->portRenamed(port, old_name, new_name);
	}

	static int processJackInstance(jack_nframes_t nframes, void *arg) {
		reinterpret_cast<InstanceAudioJack *>(arg)->process(nframes);
		return 0;
	}

	static int processJackXRun(void * arg) {
		reinterpret_cast<ProcessAudioJack *>(arg)->xrun();
		return 0;
	}

	static int processJackInstanceXRun(void * arg) {
		reinterpret_cast<InstanceAudioJack *>(arg)->xrun();
		return 0;
	}

	static void jackPortRegistration(jack_port_id_t id, int reg, void *arg) {
		reinterpret_cast<InstanceAudioJack *>(arg)->jackPortRegistration(id, reg);
	}

	static void jackInstancePortConnection(jack_port_id_t a, jack_port_id_t b, int connect, void *arg) {
		reinterpret_cast<InstanceAudioJack *>(arg)->portConnected(a, b, connect != 0);
	}

	static void processJackPortRegistration(jack_port_id_t id, int reg, void *arg) {
		reinterpret_cast<ProcessAudioJack *>(arg)->jackPortRegistration(id, reg);
	}

	static void processJackPortConnection(jack_port_id_t a, jack_port_id_t b, int connect, void *arg) {
		reinterpret_cast<ProcessAudioJack *>(arg)->portConnected(a, b, connect != 0);
	}

	void iterate_connections(jack_port_t * port, std::function<void(std::string)> func) {
		auto connections = jack_port_get_connections(port);

		if (connections != nullptr) {
			for (int i = 0; connections[i] != nullptr; i++) {
				func(std::string(connections[i]));
			}
			jack_free(connections);
		}
	}

	//sorts and compares
	bool sort_compare(const std::vector<std::string>& oldnames, std::vector<std::string> newnames) {
		std::sort(newnames.begin(), newnames.end());
		if (oldnames.size() == newnames.size()) {
			bool same = true;
			for (auto i = 0; i < oldnames.size(); i++) {
				if (oldnames[i].compare(newnames[i]) != 0) {
					same = false;
					break;
				}
			}
			return !same;
		}
		return true;
	}

#if JACK_SERVER
	jackctl_driver_t * jackctl_server_get_driver(jackctl_server_t * server, const std::string& name) {
		auto n = jackctl_server_get_drivers_list(server);
		while (n) {
			jackctl_driver_t * driver = reinterpret_cast<jackctl_driver_t *>(n->data);
			std::string dname = jackctl_driver_get_name(driver);
			if (name.compare(dname) == 0) {
				return driver;
			}
			n = jack_slist_next(n);
		}
		return nullptr;
	}
#endif


	std::set<std::string> mRNBOGraphPortGroupNames;
	std::mutex mRNBOGraphPortGroupNamesMutex;

	std::vector<std::string> port_names(const char ** ports, bool filter = false) {
		std::vector<std::string> names;
		if (ports != NULL) {
			std::lock_guard<std::mutex> guard(mRNBOGraphPortGroupNamesMutex);
			for (auto ptr = ports; *ptr != nullptr; ptr++) {
				std::string name(*ptr);
				if (!filter || mRNBOGraphPortGroupNames.count(name) != 0) {
					names.push_back(name);
				}
			}
			jack_free(ports);
		}

		//TODO sort?

		return names;
	}


	std::vector<std::string> cleanupPortNameInfo(const std::string& name)  {
		std::vector<std::string> info;
		boost::algorithm::split(info, name, boost::is_any_of(":"));
		//add an empty entry if there is only 1 entry
		if (info.size() == 1) {
			info.push_back("");
		} else {
			//if there are more than 2 entries, build them back into 2
			for (auto j = 2; j < info.size(); j++) {
				info[1] += ":" + info[j];
			}
		}
		return info;
	};

	std::string get_port_portgroup(jack_port_t* port) {
		std::string groupname;

		jack_uuid_t uuid = jack_port_uuid(port);
		if (!jack_uuid_empty(uuid)) {
			jack_description_t description;
			auto cnt = jack_get_properties(uuid, &description);
			for (auto i = 0; i < cnt; i++) {
				char* pEnd = nullptr;
				auto prop = description.properties[i];
				if (prop.key == nullptr || prop.data == nullptr) {
					continue;
				}

				std::string key(prop.key);
				std::string data(prop.data);
				if (prop.type == nullptr || strcmp(prop.type, "http://www.w3.org/2001/XMLSchema#string") == 0 || strcmp(prop.type, "https://www.w3.org/2001/XMLSchema#string") == 0 || strcmp(prop.type, "text/plain") == 0) {
					if (PORTGROUPKEY.compare(key) == 0) {
						groupname = data;
						break;
					}
				}
			}
			if (cnt > 0) {
				jack_free_description(&description, 0);
			}
		}
		return groupname;
	}
}

ProcessAudioJack::ProcessAudioJack(NodeBuilder builder, std::function<void(ProgramChange)> progChangeCallback) :
	mBuilder(builder), mJackClient(nullptr), mTransportBPMPropLast(100.0), mTransportClientUUID(0),
	mProgramChangeCallback(progChangeCallback)
{
	mPortQueue = RNBO::make_unique<moodycamel::ReaderWriterQueue<std::pair<jack_port_id_t, JackPortChange>, 32>>(32);
	mMidiQueue = RNBO::make_unique<moodycamel::ReaderWriterQueue<MidiJackEvent, 32>>(32);
	mProgramChangeQueue = RNBO::make_unique<moodycamel::ReaderWriterQueue<ProgramChange, 32>>(32);

	mRecordNode = RNBO::make_unique<JackAudioRecord>(mBuilder);

	//init aliases

	//read in config
	{
		mSampleRate = jconfig_get<double>("sample_rate").get_value_or(48000.);
		mPeriodFrames = jconfig_get<int>("period_frames").get_value_or(256);
#ifndef __APPLE__
		mCardName = jconfig_get<std::string>("card_name").get_value_or("");
		mNumPeriods = jconfig_get<int>("num_periods").get_value_or(2);
		mMIDISystem = jconfig_get<std::string>("midi_system_name").get_value_or("seq");
		mExtraArgs = jconfig_get<std::string>("extra").get_value_or("");
#endif
	}

	mBuilder([this](ossia::net::node_base * root) {
			mInfoNode = root->create_child("info");

			{
				auto n = mInfoNode->create_child("is_active");
				n->set(ossia::net::description_attribute{}, "Gives the actual status of the jack server being active or not");
				n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);

				mAudioActiveParam = n->create_parameter(ossia::val_type::BOOL);
				mAudioActiveParam->push_value(false);
			}

			auto connections = root->create_child("connections");
			connections->set(ossia::net::description_attribute{}, "Jack connections: sources and their connected sinks, disconnect and connect utilities");
			mPortAudioSourceConnectionsNode = connections->create_child("audio");
			mPortMIDISourceConnectionsNode = connections->create_child("midi");

			//ease of use connect/disconnect params
			{
				auto n = connections->create_child("connect");
				n->set(ossia::net::description_attribute{}, "connect 2 jack ports by name: source destination");
				n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::SET);
				auto param = n->create_parameter(ossia::val_type::LIST);
				param->add_callback([this](const ossia::value& val) {
					if (val.get_type() == ossia::val_type::LIST) {
						auto l = val.get<std::vector<ossia::value>>();
						std::vector<std::string> names;
						for (auto it: l) {
							if (it.get_type() == ossia::val_type::STRING) {
								names.push_back(it.get<std::string>());
							}
						}
						if (names.size() == 2) {
							jack_connect(mJackClient, names[0].c_str(), names[1].c_str());
						}
					}
				});
			}
			{
				auto n = connections->create_child("disconnect");
				n->set(ossia::net::description_attribute{}, "disconnect 2 jack ports by name: source destination");
				n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::SET);
				auto param = n->create_parameter(ossia::val_type::LIST);
				param->add_callback([this](const ossia::value& val) {
					if (val.get_type() == ossia::val_type::LIST) {
						auto l = val.get<std::vector<ossia::value>>();
						std::vector<std::string> names;
						for (auto it: l) {
							if (it.get_type() == ossia::val_type::STRING) {
								names.push_back(it.get<std::string>());
							}
						}
						if (names.size() == 2) {
							forgetMidiConnection(names[0], names[1]);
							jack_disconnect(mJackClient, names[0].c_str(), names[1].c_str());
						}
					}
				});
			}

			mPortInfoNode = mInfoNode->create_child("ports");

			{
				auto audio = mPortInfoNode->create_child("audio");
				auto midi = mPortInfoNode->create_child("midi");

				auto build = [](ossia::net::node_base * parent, const std::string name) -> ossia::net::parameter_base * {
					auto n = parent->create_child(name);
					n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
					auto p = n->create_parameter(ossia::val_type::LIST);
					return p;
				};

				mPortAudioSinksParam = build(audio, "sinks");
				mPortAudioSourcesParam = build(audio, "sources");
				mPortMidiSinksParam = build(midi, "sinks");
				mPortMidiSourcesParam = build(midi, "sources");

				mPortAliases = mPortInfoNode->create_child("aliases");
				mPortAliases->set(ossia::net::description_attribute{}, "Ports and a list of their aliases");

				mPortProps = mPortInfoNode->create_child("properties");
				mPortProps->set(ossia::net::description_attribute{}, "Ports and a list of their properties");
			}

			auto conf = root->create_child("config");
			conf->set(ossia::net::description_attribute{}, "Jack configuration parameters");

			auto control = root->create_child("control");

			mStatsPollNext = std::chrono::steady_clock::now() + stats_poll_period;
#ifndef __APPLE__
			mCardListNode = mInfoNode->create_child("alsa_cards");
			mCardNode = conf->create_child("card");

			auto card = mCardNode->create_parameter(ossia::val_type::STRING);
			mCardNode->set(ossia::net::access_mode_attribute{}, ossia::access_mode::BI);
			mCardNode->set(ossia::net::description_attribute{}, "ALSA device name");

			updateCards();
			mCardsPollNext = std::chrono::steady_clock::now() + card_poll_period;
			updateCardNodes();

			if (!mCardName.empty()) {
				card->push_value(mCardName);
			} else if (mCardNamesAndDescriptions.size()) {
				//set card name to first found non Headphones, it is our best guess
				mCardName = mCardNamesAndDescriptions.begin()->first;
				//don't pick dummy by default if we can
				if (mCardNamesAndDescriptions.size() > 1) {
					for (auto& kv: mCardNamesAndDescriptions) {
						if (kv.first != "hw:Dummy") {
							mCardName = kv.first;
							break;
						}
					}
				}
				jconfig_set(mCardName, "card_name");
			}

			//start callback and threading
			card->add_callback([this](const ossia::value& val) {
				if (val.get_type() == ossia::val_type::STRING) {
					mCardName = val.get<std::string>();
					jconfig_set(mCardName, "card_name");

					//if we're presisting extra and we switch to a new card, restore the extra with that card
					const bool persist_extra = jconfig_get<bool>(persist_extra_key).value_or(true);
					if (persist_extra && mCardName.size() && mExtraArgsParam) {
						mExtraArgsParam->push_value(jextraconfig_get<std::string>(mCardName).value_or(""));
					}
				}
			});

			{
				auto n = conf->create_child("num_periods");
				mNumPeriodsParam = n->create_parameter(ossia::val_type::INT);
				n->set(ossia::net::description_attribute{}, "Number of periods of playback latency");
				mNumPeriodsParam->push_value(mNumPeriods);

				auto dom = ossia::init_domain(ossia::val_type::INT);
				ossia::set_values(dom, { 2, 3, 4});
				n->set(ossia::net::domain_attribute{}, dom);
				n->set(ossia::net::bounding_mode_attribute{}, ossia::bounding_mode::CLIP);

				mNumPeriodsParam->add_callback([this](const ossia::value& val) {
					//TODO clamp?
					if (val.get_type() == ossia::val_type::INT) {
						mNumPeriods = val.get<int>();
						jconfig_set(mNumPeriods, "num_periods");
					}
				});
			}

			{
				auto n = conf->create_child("midi_system");
				auto p = n->create_parameter(ossia::val_type::STRING);
				n->set(ossia::net::description_attribute{}, "Which ALSA MIDI system to provide access to.");

				p->push_value(mMIDISystem);

				auto dom = ossia::init_domain(ossia::val_type::STRING);
				ossia::set_values(dom, { "seq", "raw" });
				n->set(ossia::net::domain_attribute{}, dom);
				n->set(ossia::net::bounding_mode_attribute{}, ossia::bounding_mode::CLIP);

				p->add_callback([this](const ossia::value& val) {
					if (val.get_type() == ossia::val_type::STRING) {
						auto s = val.get<std::string>();
						if (s == "raw" || s == "seq") {
							mMIDISystem = s;
							jconfig_set(mMIDISystem, "midi_system_name");
						}
					}
				});
			}

			{
				const bool persist_extra = jconfig_get<bool>(persist_extra_key).value_or(true);
				{
					auto n = conf->create_child("extra");
					auto p = mExtraArgsParam = n->create_parameter(ossia::val_type::STRING);
					n->set(ossia::net::description_attribute{}, "Extra args to be passed to jack when creating the server, these are appended after the args generated by sample_rate, period_frames, etc.");

					{
						//get out last extra config OR potentially one stored in the extra config for this card
						if (mExtraArgs.size() == 0 && persist_extra && mCardName.size()) {
							mExtraArgs = jextraconfig_get<std::string>(mCardName).value_or("");
						}
						p->push_value(mExtraArgs);
					}

					p->add_callback([this](const ossia::value& val) {
						if (val.get_type() == ossia::val_type::STRING) {
							mExtraArgs = val.get<std::string>();
							jconfig_set(mExtraArgs, "extra");
							if (mCardName.size() && jconfig_get<bool>(persist_extra_key).value_or(true)) {
								jextraconfig_set(mExtraArgs, mCardName);
							}
						}
					});
				}

				{
					auto n = conf->create_child(persist_extra_key);
					auto p = n->create_parameter(ossia::val_type::BOOL);
					n->set(ossia::net::description_attribute{}, "Should the runner save/restore \"extra\" args associated with your \"card\", useful if you switch cards.");

					p->push_value(persist_extra);
					p->add_callback([this](const ossia::value& val) {
						if (val.get_type() == ossia::val_type::BOOL) {
							jconfig_set(val.get<bool>(), persist_extra_key);
						}
					});
				}
			}
#endif
			{
				//accepted is a list of 2**n (32,... 1024)
				std::vector<ossia::value> accepted;
				for (int i = 5; i <= 10; i++) {
					accepted.push_back(1 << i);
				}
				auto n = conf->create_child("period_frames");
				mPeriodFramesParam = n->create_parameter(ossia::val_type::INT);
				n->set(ossia::net::description_attribute{}, "Frames per period");
				mPeriodFramesParam->push_value(mPeriodFrames);

				auto dom = ossia::init_domain(ossia::val_type::INT);
				ossia::set_values(dom, accepted);
				n->set(ossia::net::domain_attribute{}, dom);
				n->set(ossia::net::bounding_mode_attribute{}, ossia::bounding_mode::CLIP);

				mPeriodFramesParam->add_callback([this](const ossia::value& val) {
					//TODO clamp?
					if (val.get_type() == ossia::val_type::INT) {
						mPeriodFrames = val.get<int>();
						jconfig_set(mPeriodFrames, "period_frames");
					}
				});
			}

			{
				auto n = conf->create_child("sample_rate");
				mSampleRateParam = n->create_parameter(ossia::val_type::FLOAT);
				n->set(ossia::net::description_attribute{}, "Sample rate");
				mSampleRateParam->push_value(mSampleRate);

				auto dom = ossia::init_domain(ossia::val_type::FLOAT);
				dom.set_min(44100.0 / 2);
				n->set(ossia::net::domain_attribute{}, dom);
				n->set(ossia::net::bounding_mode_attribute{}, ossia::bounding_mode::CLIP);

				mSampleRateParam->add_callback([this](const ossia::value& val) {
					//TODO clamp?
					if (val.get_type() == ossia::val_type::FLOAT) {
						mSampleRate = val.get<float>();
						jconfig_set(mSampleRate, "sample_rate");
					}
				});
			}

			{
				auto n = control->create_child("midi_in");
				n->set(ossia::net::description_attribute{}, "MIDI connection to use for control (patcher selection)");
				mMidiInParam = n->create_parameter(ossia::val_type::LIST);
				n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::BI);
				mMidiInParam->add_callback([this](const ossia::value& val) {
					mMidiPortConnectionsChanged = true;
				});
			}

			{
				auto n = control->create_child("midi_reset");
				n->set(ossia::net::description_attribute{}, "Send MIDI reset out via graphreset port");
				auto p = mSendResetParam = n->create_parameter(ossia::val_type::IMPULSE);
				n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::BI);
				p->add_callback([this](const ossia::value& val) {
					mSendReset.store(true);
				});
			}
	});
	createClient(false);
}

ProcessAudioJack::~ProcessAudioJack() {
	setActive(false);

}

void ProcessAudioJack::process(jack_nframes_t nframes) {
	{
		auto midi_buf = jack_port_get_buffer(mJackMidiIn, nframes);
		jack_nframes_t count = jack_midi_get_event_count(midi_buf);
		jack_midi_event_t evt;
		for (auto i = 0; i < count; i++) {
			jack_midi_event_get(&evt, midi_buf, i);
			if (mProgramChangeQueue && evt.size == 2 && (evt.buffer[0] & 0xF0) == 0xC0) {
				mProgramChangeQueue->enqueue(ProgramChange { .chan = static_cast<uint8_t>(evt.buffer[0] & 0x0F), .prog = static_cast<uint8_t>(evt.buffer[1]) });
			}
		}
	}

	{
		//communicate transport state changes
		auto state = jack_transport_query(mJackClient, nullptr);
		//we only care about rolling and stopped
		bool rolling = false;
		switch (state) {
			case jack_transport_state_t::JackTransportRolling:
				rolling = true;
				//fallthrough
			case jack_transport_state_t::JackTransportStopped:
				if (rolling != mTransportRollingUpdate.load())
					mTransportRollingUpdate.store(rolling);
				break;
			default:
				break;
		}
	}

	{
		auto midiOutBuf = jack_port_get_buffer(mResetMidiOut, nframes);
		jack_midi_clear_buffer(midiOutBuf);

		bool t = true;
		if (mSendReset.compare_exchange_weak(t, false)) {
			const std::array<uint8_t, 1> r = { 0xFF };
			jack_midi_event_write(midiOutBuf, 0, r.data(), r.size());
		}
	}
}

/*
 * example raw midi aliases
 *  system:midi_capture_4
 *	  in-hw-1-0-0-Faderfox-DJ3-MIDI-1
 *	system:midi_playback_4
 *		 out-hw-1-0-0-Faderfox-DJ3-MIDI-1
 *	system:midi_capture_2
 *		 in-hw-2-0-0-Scarlett-2i4-USB-MIDI-1
 *	system:midi_playback_2
 *		 out-hw-2-0-0-Scarlett-2i4-USB-MIDI-1
 *	system:midi_capture_5
 *		 in-hw-5-0-0-QUNEO-MIDI-1
 *	system:midi_playback_5
 *		 out-hw-5-0-0-QUNEO-MIDI-1
 */


namespace {
MidiConnections::Edge midiEdge(const SetConnectionInfo& c) {
	return midiJackSavedEdge(c);
}
}

void ProcessAudioJack::refreshMidiConnections() {
	std::lock_guard<std::mutex> guard(mMidiMutex);
	if (!mJackClient) return;
	mMidiEventsPending.store(false);
	MidiJackEvent event;
	while (mMidiQueue->try_dequeue(event)) {
		if (event.type == JackPortChange::Unregister || event.type == JackPortChange::Register)
			mMidiAutoConnect.portChanged(event.source);
		if (event.type == JackPortChange::Register)
			mMidiConnections.registered(event.source);
		else if (event.type == JackPortChange::Unregister)
			mMidiConnections.removed(event.source, event.when);
		else if (event.type == JackPortChange::Connection) {
			if (event.connected) mMidiConnections.connected({event.source, event.sink});
			else mMidiConnections.disconnected({event.source, event.sink}, event.when);
		}
	}
	const auto snapshot = midiJackSnapshot(mJackClient, &mMidiConnections);
	mMidiConnections.observe(snapshot.ports, snapshot.edges);
}

void ProcessAudioJack::retryMidiConnections() {
	std::lock_guard<std::mutex> guard(mMidiMutex);
	if (!mJackClient) return;
	midiJackRetryConnections(mJackClient, mMidiConnections);
}

std::vector<MidiConnectionUpdate> ProcessAudioJack::takeMidiIdentityUpdates() {
	std::lock_guard<std::mutex> guard(mMidiMutex);
	return mMidiConnections.takeIdentityUpdates();
}

std::vector<SetConnectionInfo> ProcessAudioJack::loadConnectionBaseline(bool restart) {
	auto result = connections();
	std::lock_guard<std::mutex> guard(mMidiMutex);
	// For a restart, mark every MIDI end with its JACK name as the hint, so the
	// reload of this graph knows that an application port which is slow to
	// return is MIDI.
	if (restart) {
		std::set<std::string> midi;
		for (const auto& entry : mMidiConnections.ports()) midi.insert(entry.second.endpoint.name);
		auto hint = [&midi](const std::string& name, const std::string& port, std::string& out) {
			const auto full = name + (port.empty() ? "" : ":" + port);
			if (out.empty() && midi.count(full)) out = full;
		};
		for (auto& c : result) {
			hint(c.source_name, c.source_port_name, c.source_midi_port);
			hint(c.sink_name, c.sink_port_name, c.sink_midi_port);
		}
	}
	// Carried cables are not the set's: across a restart the MIDI graph keeps them
	// waiting itself, and they rejoin the baseline when they come back.
	if (restart) {
		const auto carried = mMidiConnections.carriedCables();
		auto jackName = [](const std::string& name, const std::string& port, const std::string& hint) {
			return !hint.empty() ? hint : name + (port.empty() ? "" : ":" + port);
		};
		std::erase_if(result, [&](const SetConnectionInfo& c) {
			return carried.count({jackName(c.source_name, c.source_port_name, c.source_midi_port),
				jackName(c.sink_name, c.sink_port_name, c.sink_midi_port)}) != 0;
		});
	}
	for (const auto& edge : mMidiConnections.pending()) {
		// A load without control connections keeps old control cables pending, but the
		// loaded set never contained them. They join the baseline when restored.
		if (edge.carried) continue;
		// Like a saved row: a device is addressed by its alias, its JACK name is a hint.
		auto address = [](const MidiConnections::Endpoint& e) {
			return cleanupPortNameInfo(e.identity.empty() || e.alias.empty() ? e.name : e.alias);
		};
		auto source = address(edge.source), sink = address(edge.sink);
		SetConnectionInfo c(source[0], source[1], sink[0], sink[1]);
		c.source_midi_identity = edge.source.identity;
		c.sink_midi_identity = edge.sink.identity;
		// A waiting cable's JACK name is stale by nature. For a restart it marks a
		// MIDI port that was waiting. In a baseline it must neither be mistaken
		// for the live port that has that name now, nor may two waiting cables
		// of identical devices fold into one: each gets an address of its own.
		if (restart) {
			c.source_midi_port = edge.source.name;
			c.sink_midi_port = edge.sink.name;
		} else {
			const auto waiting = "waiting:" + std::to_string(&edge - mMidiConnections.pending().data()) + ":";
			c.source_midi_port = waiting + edge.source.name;
			c.sink_midi_port = waiting + edge.sink.name;
		}
		result.push_back(std::move(c));
	}
	return result;
}

void ProcessAudioJack::connectionsSaved(const std::vector<SetConnectionInfo>& snapshot) {
	// Incorporate removals during the database write before committing the user's
	// choice. Only edges absent from the actual saved snapshot are forgotten.
	refreshMidiConnections();
	std::vector<MidiConnections::Edge> saved;
	for (const auto& c : snapshot) saved.push_back(midiEdge(c));
	std::lock_guard<std::mutex> guard(mMidiMutex);
	mMidiConnections.saved(saved);
}

void ProcessAudioJack::forgetMidiConnection(const std::string& source, const std::string& sink) {
	std::lock_guard<std::mutex> guard(mMidiMutex);
	mMidiConnections.forgetNames(source, sink);
}

void ProcessAudioJack::editMidiConnections(const std::string& port, bool source, const std::set<std::string>& peers) {
	std::lock_guard<std::mutex> guard(mMidiMutex);
	mMidiConnections.edit(port, source, peers);
}

bool ProcessAudioJack::connect(const std::vector<SetConnectionInfo>& connections, bool withControlConnections, bool retainBaseline) {
	// Each load replaces the previous restoration generation, including legacy sets.
	clearLinkAudioPendingConnections();
	if (mJackClient) {
		refreshMidiConnections();
		{
			std::lock_guard<std::mutex> guard(mMidiMutex);
			mMidiConnections.clear(!withControlConnections, !retainBaseline);
		}

		// A serial-less device in another saved cable's socket is not available to
		// this load's other cables, whichever order they are processed in.
		{
			std::vector<MidiConnections::Edge> claims;
			for (auto& info: connections) {
				if (info.sink_name == CONTROL_CLIENT_NAME && !withControlConnections) continue;
				claims.push_back(midiEdge(info));
			}
			std::lock_guard<std::mutex> guard(mMidiMutex);
			mMidiConnections.claim(claims);
		}

		MidiConnections::Selection midiSelection;
		for (auto& info: connections) {
			if (info.sink_name == CONTROL_CLIENT_NAME && !withControlConnections) {
				continue;
			}
			{
				std::lock_guard<std::mutex> guard(mMidiMutex);
				midiJackLoadEdge(mJackClient, mMidiConnections, midiEdge(info), &midiSelection, retainBaseline);
			}

			//Every edge involving jack_transport_link gets reasserted for a while, whether or not
			//this attempt reported success. Its slot ports come up asynchronously, so a connect can
			//be too early; and it cycles jack_deactivate/jack_activate around a structural slot
			//change, restoring only what it snapshotted first, so a connect that succeeded during
			//that window can still be dropped. See PendingLinkConnection.
			if (info.source_name == linkaudio_transport_client_name ||
					info.sink_name == linkaudio_transport_client_name) {
				std::lock_guard<std::mutex> guard(mPendingConnectionsMutex);
				pendLinkAudioConnection(info, std::chrono::steady_clock::now() + linkaudio_connect_retry_period);
				//remembered for the whole life of the loaded set, so a jack_transport_link restart
				//can re-arm them once its slot ports are back
				mLinkAudioSetConnections.push_back(info);
			}
		}
		{
			std::lock_guard<std::mutex> guard(mMidiMutex);
			mMidiConnections.releaseClaims();
		}
		refreshMidiConnections();
		return true;
	}
	return false;
}

void ProcessAudioJack::retryLinkAudioPendingConnections() {
	if (!mJackClient)
		return;

	//Prune what's aged out and take a copy of the rest, all under the lock -- the entries stay in
	//place rather than being swapped out and put back, so a set load landing mid-retry can clear
	//them without our resurrecting the outgoing set's edges afterwards.
	std::vector<SetConnectionInfo> retry;
	{
		std::lock_guard<std::mutex> guard(mPendingConnectionsMutex);
		const auto now = std::chrono::steady_clock::now();
		mLinkAudioPendingConnections.erase(
				std::remove_if(mLinkAudioPendingConnections.begin(), mLinkAudioPendingConnections.end(),
					[&now](const PendingLinkConnection& p) { return p.until <= now; }),
				mLinkAudioPendingConnections.end());
		for (auto& p: mLinkAudioPendingConnections)
			retry.push_back(p.info);
	}

	//Deliberately not via connect(): that queues, and these are already queued. The alias
	//rewriting connect() does is for physical raw_midi ports, which a Link Audio slot never is.
	for (auto& info: retry) {
		std::string source = info.source_name;
		if (info.source_port_name.size())
			source += (std::string(":") + info.source_port_name);
		std::string sink = info.sink_name;
		if (info.sink_port_name.size())
			sink += (std::string(":") + info.sink_port_name);
		//EEXIST when it's already there, which is the common case once things have settled
		jack_connect(mJackClient, source.c_str(), sink.c_str());
	}
}

void ProcessAudioJack::pendLinkAudioConnection(const SetConnectionInfo& info, std::chrono::time_point<std::chrono::steady_clock> until) {
	for (auto& p: mLinkAudioPendingConnections) {
		if (p.info.source_name == info.source_name && p.info.source_port_name == info.source_port_name &&
				p.info.sink_name == info.sink_name && p.info.sink_port_name == info.sink_port_name) {
			//already reasserting this edge; just give it the longer window
			if (p.until < until)
				p.until = until;
			return;
		}
	}
	mLinkAudioPendingConnections.push_back({ info, until });
}

void ProcessAudioJack::clearLinkAudioPendingConnections() {
	std::lock_guard<std::mutex> guard(mPendingConnectionsMutex);
	mLinkAudioPendingConnections.clear();
	mLinkAudioSetConnections.clear();
}

//jack_transport_link's slot ports have (re-)appeared, so the loaded set's edges to them are worth
//attempting again. Deliberately not conditioned on the set's arrangement still being held: the
//user taking over the slots changes which arrangement survives a restart, not whose connections
//these are.
void ProcessAudioJack::rependLinkAudioSetConnections() {
	std::lock_guard<std::mutex> guard(mPendingConnectionsMutex);
	const auto until = std::chrono::steady_clock::now() + linkaudio_connect_retry_period;
	for (auto& info: mLinkAudioSetConnections)
		pendLinkAudioConnection(info, until);
}

boost::optional<SetLinkAudioInfo> ProcessAudioJack::linkAudioSetup() {
	std::lock_guard<std::mutex> guard(mLinkAudioDesiredMutex);
	//An arrangement still on its way to jack_transport_link is what the set means to have, even
	//though nothing live reflects it yet -- and that covers the dangerous case: jtl is down, the
	//live slots are empty because it took them with it, and a save in that window would otherwise
	//write the emptiness down and erase the set's arrangement.
	if (mLinkAudioDesired && !mLinkAudioDesiredConverged)
		return *mLinkAudioDesired;
	//Nothing has ever told us what the arrangement is -- no jack_transport_link, or none that has
	//reached us yet -- so this runner has nothing to record. Saying "no slots" here is a claim we
	//can't support, and loading the set back would act on it.
	if (!mLinkAudioEverAvailable && !mLinkAudioDesired)
		return boost::none;
	//What jack_transport_link last told us, which is the live arrangement whenever it's running and
	//the last one we knew while it isn't.
	return mLinkAudioLastLive;
}

void ProcessAudioJack::setLinkAudioSetup(const SetLinkAudioInfo& setup) {
	{
		std::lock_guard<std::mutex> guard(mLinkAudioDesiredMutex);
		mLinkAudioDesired = setup;
		mLinkAudioDesiredSent = false;
		//Reset with the arrangement, not later in applyLinkAudioDesired: that only runs when there's
		//an endpoint, and until it does, a leftover `converged` from the *previous* set would let a
		//pending slot change be read as a user edit and mark this set dirty before it has even been
		//applied.
		mLinkAudioDesiredConverged = false;
		//bound how long slot changes are attributed to this load rather than to the user
		mLinkAudioDesiredSuppressUntil = std::chrono::steady_clock::now() + linkaudio_apply_suppress_period;
	}
	//the outgoing set's edges are not ours to reassert anymore
	clearLinkAudioPendingConnections();
	//try immediately: if we already have an endpoint there's no reason to wait for the next tick
	applyLinkAudioDesired();
}

void ProcessAudioJack::linkAudioUserTookOver() {
	std::lock_guard<std::mutex> guard(mLinkAudioDesiredMutex);
	//From here the live arrangement is the user's, not the set's: stop holding the set's, so a
	//jack_transport_link restart reinstates what they have now rather than reverting their edit.
	//(The set is marked dirty by the usual comparison against what it stores.)
	mLinkAudioDesired = boost::none;
	mLinkAudioDesiredConverged = false;
	// Slot edits supersede restoration, including edges to slots the user removes.
	clearLinkAudioPendingConnections();
}

bool ProcessAudioJack::takeLinkAudioSetupChanged() {
	{
		std::lock_guard<std::mutex> guard(mLinkAudioDesiredMutex);
		//A set's arrangement is still on its way to jack_transport_link, so the slot list is expected
		//to move and none of that movement is a user edit -- swallow it, or loading a set would
		//immediately mark it dirty. Once jtl confirms the arrangement we report changes again: the
		//desired setup is still held for restart recovery, but it is no longer in flight.
		//
		//Time-bounded as well as convergence-bounded, and re-armed on every re-apply. If an
		//arrangement never converges -- jtl won't accept part of it, or it isn't running at all --
		//suppressing forever would silently swallow every later edit the user makes. After the
		//window we report changes again, and let the comparison against the set decide.
		//
		//Note what that comparison sees in the never-converged case: linkAudioSetup() answers with
		//the arrangement the set asked for, not the one jtl settled on, so a reported change there
		//compares equal and the set stays clean. That is the right answer -- saving would write back
		//exactly what is already stored, so there is nothing unsaved -- and it is why nothing here
		//needs to manufacture a change when the window lapses. A user edit is a different matter,
		//and it isn't suppressed at all: editing a slot releases the desired arrangement outright
		//(linkAudioUserTookOver), so this whole branch stops applying from that point on.
		if (mLinkAudioDesired && !mLinkAudioDesiredConverged &&
				std::chrono::steady_clock::now() < mLinkAudioDesiredSuppressUntil) {
			mLinkAudioSetupChanged.store(false);
			return false;
		}
	}
	return mLinkAudioSetupChanged.exchange(false);
}

//main thread only (processEvents, or a set load): queue the two declarative commands that make
//jack_transport_link's slot list match the loaded set
void ProcessAudioJack::applyLinkAudioDesired() {
	std::vector<std::string> sends;
	std::vector<std::string> receives; //flattened peer, channel pairs
	{
		std::lock_guard<std::mutex> guard(mLinkAudioDesiredMutex);
		//No endpoint means the commands would be dropped, so stay pending and try again once
		//updateJTLEndpoint finds one. mLinkAudioDesiredSent is cleared with the endpoint
		//(unregisterJTLListener), which is what re-applies this after a jack_transport_link restart.
		if (!mLinkAudioDesired || mLinkAudioDesiredSent || !mJTLSender)
			return;
		mLinkAudioDesiredSent = true;
		mLinkAudioDesiredConverged = false;

		sends = mLinkAudioDesired->sends;
		for (auto& r: mLinkAudioDesired->receives) {
			receives.push_back(r.peer);
			receives.push_back(r.channel);
		}
	}

	//A re-apply means jack_transport_link went away and came back, so its slot ports are new and the
	//set's edges to them are gone. Give them another window to be reasserted; on the first apply of
	//a load this is empty, because connect() runs after us and arms them itself. (This is not the
	//only site that re-arms them -- see syncLinkAudioFromState, which does it whether or not the
	//set's arrangement is still held, and the port registration handler in processEvents.)
	rependLinkAudioSetConnections();

	//One message per list, rather than add/remove per slot: jack_transport_link applies each in a
	//single reconcile pass, so the ports appear once and the connections settle once.
	queueJTLCommand(jtlStringsMessage(jtl_sinks_set_address, sends));
	queueJTLCommand(jtlStringsMessage(jtl_sources_set_address, receives));
}

std::vector<SetConnectionInfo> ProcessAudioJack::connections() {
	refreshMidiConnections();
	std::vector<SetConnectionInfo> conn;
	if (!mJackClient) {
		return conn;
	}

	const char ** sources = nullptr;

	if ((sources = jack_get_ports(mJackClient, nullptr, nullptr, JackPortIsOutput)) != nullptr) {
		for (size_t i = 0; sources[i] != nullptr; i++) {
			std::string name(sources[i]);
		 	jack_port_t * src = jack_port_by_name(mJackClient, name.c_str());
			if (!src) {
				continue;
			}

			//ignore hidden
			{
				auto pg = get_port_portgroup(src);
				if (RNBO_HIDDEN_PORTGROUP == pg) {
					//std::cout << "ignoring hidden source port " << name << std::endl;
					continue;
				}
			}

			std::vector<std::string> src_info = cleanupPortNameInfo(name);
			iterate_connections(src, [&conn, &src_info, src, this](std::string sinkname) {
					jack_port_t * dst = jack_port_by_name(mJackClient, sinkname.c_str());
					if (!dst) {
						return;
					}
					auto pg = get_port_portgroup(dst);
					if (RNBO_HIDDEN_PORTGROUP != pg) {
						std::vector<std::string> sink_info = cleanupPortNameInfo(sinkname);
						SetConnectionInfo edge(src_info[0], src_info[1], sink_info[0], sink_info[1]);
						{
							std::lock_guard<std::mutex> guard(mMidiMutex);
							const auto& ports = mMidiConnections.ports();
							auto source = ports.find(jack_uuid_to_index(jack_port_uuid(src)));
							auto sink = ports.find(jack_uuid_to_index(jack_port_uuid(dst)));
							if (source != ports.end()) midiJackStoreEndpoint(edge, source->second, true);
							if (sink != ports.end()) midiJackStoreEndpoint(edge, sink->second, false);
						}
						conn.push_back(std::move(edge));
					} else {
						//std::cout << "ignoring hidden sink port " << sinkname << std::endl;
					}
			});
		}
		jack_free(sources);
	}

	// A deferred Link edge is still part of the set while its ports are unavailable or
	// being restored. Save and dirty comparison must see the same intended graph.
	{
		std::lock_guard<std::mutex> guard(mPendingConnectionsMutex);
		for (auto& edge : mLinkAudioSetConnections) {
			auto source = edge.source_name + ":" + edge.source_port_name;
			auto sink = edge.sink_name + ":" + edge.sink_port_name;
			auto same = [&edge](const SetConnectionInfo& other) {
				return edge.source_name == other.source_name && edge.source_port_name == other.source_port_name &&
					edge.sink_name == other.sink_name && edge.sink_port_name == other.sink_port_name;
			};
			bool pending = std::any_of(mLinkAudioPendingConnections.begin(), mLinkAudioPendingConnections.end(),
				[&same](const PendingLinkConnection& p) { return same(p.info); });
			if ((pending || !jack_port_by_name(mJackClient, source.c_str()) || !jack_port_by_name(mJackClient, sink.c_str())) &&
				std::none_of(conn.begin(), conn.end(), same)) {
				conn.push_back(edge);
			}
		}
	}

	return conn;
}

void ProcessAudioJack::forgetConnectionsForClient(const std::string& name) {
	refreshMidiConnections();
	{
		std::lock_guard<std::mutex> guard(mMidiMutex);
		mMidiConnections.forgetClient(name);
	}
	std::lock_guard<std::mutex> guard(mPendingConnectionsMutex);
	auto matches = [&name](const SetConnectionInfo& edge) {
		return edge.source_name == name || edge.sink_name == name;
	};
	std::erase_if(mLinkAudioSetConnections, matches);
	std::erase_if(mLinkAudioPendingConnections, [&matches](const PendingLinkConnection& pending) {
		return matches(pending.info);
	});
}

void ProcessAudioJack::disconnect(const std::vector<SetConnectionInfo>& connections) {
	for (auto c: connections) {
		std::string source = c.source_name + ":" + c.source_port_name;
		std::string sink = c.sink_name + ":" + c.sink_port_name;
		forgetMidiConnection(source, sink);
		jack_disconnect(mJackClient, source.c_str(), sink.c_str());
	}
}

bool ProcessAudioJack::isActive() {
	std::lock_guard<std::mutex> guard(mMutex);
	return mJackClient != nullptr;
}

bool ProcessAudioJack::setActive(bool active, bool withServer) {
	if (active) {
		//only force a server if we have done it before or we've never created a client
		auto createServer = withServer && (mHasCreatedServer || !mHasCreatedClient);
		return createClient(createServer);
	} else {
		//before anything else: stop jack_transport_link pushing Link Audio state at a port we're
		//about to stop reading
		unregisterJTLListener();
		{
			std::lock_guard<std::mutex> guard(mLinkAudioStateMutex);
			mLinkAudioState = LinkAudioState();
		}

		mRecordNode->close();
		mBuilder([this](ossia::net::node_base * root) {
			if (mTransportNode) {
				if (root->remove_child("transport")) {
					mTransportNode = nullptr;
				}
			}

			if (mLinkNode) {
				if (root->remove_child("link")) {
					mLinkNode = nullptr;
					mLinkAudioNode = nullptr;
					mLinkAudioSourceListNode = nullptr;
					mLinkAudioSinkListNode = nullptr;
					mLinkAudioAvailableParam = nullptr;
					mLinkAudioChannelsParam = nullptr;
					mLinkAudioSourcesOrderParam = nullptr;
					mLinkAudioSinksOrderParam = nullptr;
					mLinkAudioSourceSlots.clear();
					mLinkAudioSinkSlots.clear();
				}
			}

			std::vector<ossia::value> empty;
			mPortAudioSinksParam->push_value(empty);
			mPortAudioSourcesParam->push_value(empty);
			mPortMidiSinksParam->push_value(empty);
			mPortMidiSourcesParam->push_value(empty);
			mPortAliases->clear_children();
			mPortProps->clear_children();
			mPortAudioSourceConnectionsNode->clear_children();
			mPortMIDISourceConnectionsNode->clear_children();
		});

		std::lock_guard<std::mutex> guard(mMutex);
		if (mJackClient) {
			jack_client_close(mJackClient);
			mJackClient = nullptr;
			std::lock_guard<std::mutex> midiGuard(mMidiMutex);
			mMidiConnections.restart();
			MidiJackEvent event;
			while (mMidiQueue->try_dequeue(event)) {}
			mMidiAutoConnect = MidiAutoConnect();
		}
#if JACK_SERVER
		if (mJackServer) {
			jackctl_server_stop(mJackServer);
			if (jack_midi_driver_name.size()) {
				jackctl_driver_t * midiDriver = jackctl_server_get_driver(mJackServer, jack_midi_driver_name);
				if (midiDriver != nullptr && jackctl_driver_get_type(midiDriver) == JackSlave) {
					jackctl_server_remove_slave(mJackServer, midiDriver);
				}
			}
			jackctl_server_close(mJackServer);
			jackctl_server_destroy(mJackServer);
			mJackServer = nullptr;
		}
#endif
		mAudioActiveParam->push_value(false);
		return false;
	}
}

//Controller is holding onto build mutex, so feel free to build and don't lock it
void ProcessAudioJack::processEvents(std::function<void(ConnectionChange)> connectionChangeCallback) {
	auto now = steady_clock::now();
	bool midiRefreshed = false;

#ifndef __APPLE__
		if (mCardsPollNext < now) {
			mCardsPollNext = std::chrono::steady_clock::now() + card_poll_period;
			if (updateCards()) {
				updateCardNodes();
			}
		}
#endif

	{
		std::lock_guard<std::mutex> guard(mMutex);
		if (mJackClient == nullptr)
			return;
		{
			std::lock_guard<std::mutex> pendingGuard(mPendingConnectionsMutex);
			auto count = mLinkAudioPendingConnections.size();
			std::erase_if(mLinkAudioPendingConnections, [&now](const PendingLinkConnection& p) { return p.until <= now; });
			if (count != mLinkAudioPendingConnections.size() && connectionChangeCallback) {
				connectionChangeCallback(ConnectionChange::invalidate());
			}
		}

		if (mMidiPollNext <= now || mMidiEventsPending.load()) {
			refreshMidiConnections();
			mMidiPollNext = now + std::chrono::milliseconds(250);
			midiRefreshed = true;
		}

		//update stats
		{
			if (mStatsPollNext < now) {
				mStatsPollNext = std::chrono::steady_clock::now() + stats_poll_period;

				//report
				auto c = mXRunCount.load();
				if (c != mXRunCountLast) {
					mXRunCountLast = c;
					mXRunCountParam->push_value(c);
				}
				mCPULoadParam->push_value(jack_cpu_load(mJackClient));
			}
		}

		if (mTransportBarBeatParam){
			jack_position_t jackPos;
			jack_transport_query(mJackClient, &jackPos);
			if (jackPos.valid & JackPositionBBT) {
				if (jackPos.beat != mTransportBeatLast || jackPos.bar != mTransportBarLast) {
					mTransportBarLast = jackPos.bar;
					mTransportBeatLast = jackPos.beat;

					std::vector<ossia::value> v = {
						static_cast<int>(mTransportBarLast),
						static_cast<int>(mTransportBeatLast)
					};

					mTransportBarBeatParam->push_value(v);
				}
			}
		}

		//Publish the capability from the main thread, like every other node here. True while a
		//jack_transport_link that implements the time signature is currently pushing it; see
		//mTransportTimeSigSeenMs for why this is recency rather than a latch.
		if (mTransportTimeSigAvailableParam) {
			const int64_t seenMs = mTransportTimeSigSeenMs.load();
			const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					now.time_since_epoch()).count();
			const bool avail = seenMs != 0 && (nowMs - seenMs) < jtl_timesig_capability_timeout.count();
			if (avail != mTransportTimeSigAvailableLast) {
				mTransportTimeSigAvailableLast = avail;
				mTransportTimeSigAvailableParam->push_value(avail);
			}
		}

		//jack_transport_link is the sole writer of time_sig; it pushes /jacklink/state/transport/timesig
		//and handleLinkTransportOSC records it here for us to reconcile on the main thread
		if (mTransportTimeSigParam && mTransportTimeSigNeedsSync.exchange(false)) {
			TransportTimeSig sig;
			{
				std::lock_guard<std::mutex> guard(mTransportTimeSigMutex);
				sig = mTransportTimeSigState;
			}
			if (sig.beatsPerBar != mTransportBeatsPerBarLast || sig.beatType != mTransportBeatTypeLast) {
				mTransportBeatsPerBarLast = sig.beatsPerBar;
				mTransportBeatTypeLast = sig.beatType;

				std::vector<ossia::value> v = {
					mTransportBeatsPerBarLast,
					mTransportBeatTypeLast,
				};

				mTransportTimeSigParam->push_value(v);
			}
		}

		{
			std::pair<jack_port_id_t, JackPortChange> entry;
			bool linkAudioPortRegistered = false;
			while (mPortQueue->try_dequeue(entry)) {
				if (connectionChangeCallback) {
					connectionChangeCallback(ConnectionChange::invalidate());
				}
				if (entry.second == JackPortChange::Register) {
					auto port = jack_port_by_id(mJackClient, entry.first);
					connectToMidiIf(port);

					//A jack_transport_link slot port has appeared. That is the event the loaded set's
					//edges to it are waiting on, and it doesn't only happen at load or after a jtl
					//restart: a receive slot's port materializes when its remote Link peer joins,
					//which can be long after the retry window from either of those has expired.
					if (port != nullptr) {
						const char * pname = jack_port_name(port);
						if (pname != nullptr && std::string(pname).starts_with(linkaudio_transport_client_name + ":"))
							linkAudioPortRegistered = true;
					}
				}

				if (entry.second == JackPortChange::Connection) {
					auto port = jack_port_by_id(mJackClient, entry.first);
					if (port != nullptr) {
						std::string name(jack_port_name(port));

						mPortConnectionUpdates.insert(name);
						mPortConnectionPoll = now + port_poll_timeout;
					}
				} else {
					mPortPoll = now + port_poll_timeout;
				}
			}

			//once for the batch: a structural change registers a whole slot's worth of ports at a time
			if (linkAudioPortRegistered)
				rependLinkAudioSetConnections();
		}

		//manage port connections/disconnections to and from oscquery
		auto doConnectDisconnectFromParam = [this, &connectionChangeCallback](const std::string& portname, jack_port_t * port, bool isSource, ossia::net::parameter_base * param) {
			if (connectionChangeCallback) {
				connectionChangeCallback(ConnectionChange::invalidate());
			}
			std::vector<ossia::value> values; //accumulate "good" values in case we need to update the param
			std::set<std::string> toConnect;
			auto val = param->value();

			bool updateParam = false;
			if (val.get_type() == ossia::val_type::LIST) {
				auto l = val.get<std::vector<ossia::value>>();
				for (auto it: l) {
					if (it.get_type() == ossia::val_type::STRING) {
						toConnect.insert(it.get<std::string>());
					}
				}
			} else {
				updateParam = true;
			}

			editMidiConnections(portname, isSource, toConnect);

			// A user edit must override pending restoration, including edits made before a
			// destination port appears. Backend observations use quiet pushes below.
			if (isSource) {
				std::lock_guard<std::mutex> guard(mPendingConnectionsMutex);
				auto removed = [&portname, &toConnect](const SetConnectionInfo& edge) {
					return edge.source_name + ":" + edge.source_port_name == portname &&
						!toConnect.count(edge.sink_name + ":" + edge.sink_port_name);
				};
				std::erase_if(mLinkAudioSetConnections, removed);
				std::erase_if(mLinkAudioPendingConnections, [&removed](const PendingLinkConnection& p) { return removed(p.info); });
			}

			//check existing connections, disconnect anything that is connected but not in the list
			iterate_connections(port, [&toConnect, &portname, this, isSource, &values](std::string n) {
					if (toConnect.count(n)) {
						values.push_back(n);
						toConnect.erase(n);
					} else if (isSource) {
						jack_disconnect(mJackClient, portname.c_str(), n.c_str());
					} else {
						jack_disconnect(mJackClient, n.c_str(), portname.c_str());
					}
			});

			for (auto& n: toConnect) {
				if (!jack_port_connected_to(port, n.c_str())) {
					int r;
					if (isSource) {
						r = jack_connect(mJackClient, portname.c_str(), n.c_str());
					} else {
						r = jack_connect(mJackClient, n.c_str(), portname.c_str());
					}

					//connection can't be made, need to remove it from the param
					if (r == 0 || r == EEXIST) {
						values.push_back(n);
					} else {
						updateParam = true;
					}
				}
			}
			if (updateParam) {
				param->push_value_quiet(values);
			}
		};

		if (mMidiPortConnectionsChanged) {
			mMidiPortConnectionsChanged = false;
			std::string name(jack_port_name(mJackMidiIn));
			doConnectDisconnectFromParam(name, mJackMidiIn, false, mMidiInParam);
		}

		//update source connections from param
		auto doUpdate = [this, &doConnectDisconnectFromParam](std::set<std::string>& updates, ossia::net::node_base * parent) {
			for (auto name: updates) {
				auto node = parent->find_child(name);
				if (node == nullptr)
					continue;
				auto param = node->get_parameter();
				if (param == nullptr)
					continue;
				auto port = jack_port_by_name(mJackClient, name.c_str());
				if (port != nullptr) {
					doConnectDisconnectFromParam(name, port, true, param);
				}
			}
			updates.clear();
		};
		doUpdate(mSourceAudioPortConnectionUpdates, mPortAudioSourceConnectionsNode);
		doUpdate(mSourceMIDIPortConnectionUpdates, mPortMIDISourceConnectionsNode);

		if (midiRefreshed) {
			retryMidiConnections();
			const char** ports = jack_get_ports(mJackClient, nullptr, JACK_DEFAULT_MIDI_TYPE, 0);
			if (ports) {
				for (auto p = ports; *p; ++p) connectToMidiIf(jack_port_by_name(mJackClient, *p));
				jack_free(ports);
			}
		}

		{
			auto updateParamFromJack = [this, &connectionChangeCallback](const std::string& portname, jack_port_t * port, bool isSource, ossia::net::parameter_base * param) {
				//get the current param values
				std::set<std::string> notInJack;
				auto val = param->value();
				bool update = false;
				if (val.get_type() == ossia::val_type::LIST) {
					auto l = val.get<std::vector<ossia::value>>();
					for (auto it: l) {
						if (it.get_type() == ossia::val_type::STRING) {
							notInJack.insert(it.get<std::string>());
						}
					}
				} else {
					update = true;
				}

				bool inJackNotParam = false;
				std::vector<ossia::value> values; //accumulate "good" values in case we need to update the param
				std::vector<std::vector<std::string>> connections;
				iterate_connections(port, [&values, &connections, &inJackNotParam, &notInJack](std::string n) {
						inJackNotParam = inJackNotParam || notInJack.erase(n) == 0;
						values.push_back(n);
						connections.push_back(cleanupPortNameInfo(n));
				});

				//if there are any remaining names in the set that we didn't see via jack
				//or there are any params that jack sees but aren't in the param list
				//push an update
				if (update || !notInJack.empty() || inJackNotParam) {
					param->push_value_quiet(values);
					//notify changes
					if (connectionChangeCallback) {
						connectionChangeCallback(ConnectionChange(cleanupPortNameInfo(portname), isSource, connections));
					}
				}
			};

			if (mPortPoll && mPortPoll.get() < now) {
				mPortPoll.reset();
				updatePorts();
				//jack-transport-link ports may have just (re)appeared; retry any deferred routing
				retryLinkAudioPendingConnections();
				if (connectionChangeCallback) {
					connectionChangeCallback(ConnectionChange::invalidate());
				}
			}
			if (mPortConnectionPoll && mPortConnectionPoll.get() < now) {
				std::set<std::string> names;
				std::swap(mPortConnectionUpdates, names);
				mPortConnectionPoll.reset();

				//find ports that have connection updates, query jack and update param if needed
				for (auto name: names) {
					auto port = jack_port_by_name(mJackClient, name.c_str());
					if (port == nullptr) {
						continue;
					}

					if (port == mJackMidiIn) {
						updateParamFromJack(name, port, false, mMidiInParam);
					} else {
						auto flags = jack_port_flags(port);
						auto type = jack_port_type(port);
						//only care about outputs "sources"
						if (flags & JackPortIsOutput) {
							ossia::net::node_base * parent = nullptr;

							if (strcmp(type, JACK_DEFAULT_AUDIO_TYPE) == 0) {
								parent = mPortAudioSourceConnectionsNode;
							} else if (strcmp(type, JACK_DEFAULT_MIDI_TYPE) == 0) {
								parent = mPortMIDISourceConnectionsNode;
							} else {
								continue;
							}
							auto node = parent->find_child(name);
							if (node == nullptr)
								continue;
							auto param = node->get_parameter();
							if (param != nullptr) {
								updateParamFromJack(name, port, true, param);
							}
						}
					}
				}
			}
		}

		if (mPortPropertyPoll && mPortPropertyPoll.get() < now) {
			mPortPropertyPoll.reset();

			std::set<std::string> names;
			std::swap(mPortPropertyUpdates, names);

			for (auto name: names) {
				jack_port_t * port = jack_port_by_name(mJackClient, name.c_str());
				if (port != nullptr) {
					updatePortProperties(port);
				}
			}
		}

		auto transportClient = mTransportClientUUID.load();
		bool hasProperty = !jack_uuid_empty(transportClient);
		//manage BPM between 2 incoming async sources, prefer OSCQuery
		//OSCQuery and Jack Properties
		auto v = mTransportBPMParam->value();
		float bpm = (v.get_type() == ossia::val_type::FLOAT) ? v.get<float>() : 100.0;

		//if the incoming OSCQuery value has changed, report the property
		if (mTransportBPMLast != bpm) {
			mTransportBPMLast = bpm;
			if (hasProperty) {
				std::string bpms = std::to_string(bpm);
				mTransportBPMPropLast.store(bpm);
				jack_set_property(mJackClient, transportClient, bpm_property_key.c_str(), bpms.c_str(), bpm_property_type);
			}
		} else if (hasProperty) {
			//property value changed, report out
			bpm = mTransportBPMPropLast.load();
			if (mTransportBPMLast != bpm) {
				mTransportBPMLast = bpm;
				mTransportBPMParam->push_value(bpm);
			}
		}

		//report transport start/stop state
		bool rolling = mTransportRollingUpdate.load();
		if (rolling != mTransportRollingLast.load()) {
			mTransportRollingLast.store(rolling);
			mTransportRollingParam->push_value(rolling);
		}

		{
			jack_uuid_t transportClient = mTransportClientUUID.load();
			if (mLinkSyncNeedsUpdate && !jack_uuid_empty(transportClient) && mJackClient) {
				mLinkSyncNeedsUpdate = false;
				bool v = jconfig_get<bool>("linksync_transport").get_value_or(true);
				std::string s = v ? "true" : "false";
				jack_set_property(mJackClient, transportClient, linksync_property_key.c_str(), s.c_str(), linksync_property_type);
			}
			//master Link on/off, the one Link setting still carried by metadata
			if (mLinkEnabledNeedsWrite.exchange(false) && !jack_uuid_empty(transportClient) && mJackClient) {
				const char * s = mLinkEnabledWrite.load() ? "true" : "false";
				jack_set_property(mJackClient, transportClient, link_enabled_key.c_str(), s, link_enabled_property_type);
			}
		}

		//Link Audio: keep jack_transport_link's endpoint current, send queued commands, then re-sync
		//the subtree from the state it has pushed us. We avoid syncing on the same tick as a command
		//so we don't briefly push a just-set param back to its old value before jtl answers.
		updateJTLEndpoint(now);
		//a loaded set's slots, once there's somewhere to send them (and again if that changed)
		applyLinkAudioDesired();
		if (!flushJTLCommands() && mLinkAudioNeedsSync.exchange(false)) {
			syncLinkAudioFromState();
		}
	}

	//without mMutex in case it calls back into something that needs it
	ProgramChange c;
	while (mProgramChangeQueue->try_dequeue(c)) {
		mProgramChangeCallback(c);
	}
}

bool ProcessAudioJack::updateCards() {
	fs::path alsa_cards("/proc/asound/cards");
	if (!fs::exists(alsa_cards)) {
		return false;
	}

	std::map<std::string, std::string> nameDesc;
	std::ifstream i(alsa_cards.string());

	//get all the lines, use semi instead of new line because regex doesn't support newline
	std::string value;
	std::string line;
	while (std::getline(i, line)) {
		value += (line + ";");
	}
	value += ";";
	std::smatch m;
	while (std::regex_search(value, m, alsa_card_regex)) {
		auto desc = m[3].str() + "\n" + m[4].str();
		auto name = std::string("hw:") + m[2].str();
		auto index = std::string("hw:") + m[1].str();
		value = m.suffix().str();
		nameDesc.insert({name, desc});
		nameDesc.insert({index, desc});
	}

	if (nameDesc != mCardNamesAndDescriptions) {
		mCardNamesAndDescriptions.swap(nameDesc);
		return true;
	}
	return false;
}

void ProcessAudioJack::updateCardNodes() {
	if (!mCardNode || !mCardListNode) {
		return;
	}

	std::vector<ossia::value> accepted;
	mCardListNode->clear_children();
	for (auto& kv: mCardNamesAndDescriptions) {
		accepted.push_back(kv.first);
		auto n = mCardListNode->create_child(kv.first);
		auto c = n->create_parameter(ossia::val_type::STRING);
		n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
		c->push_value(kv.second);
	}

	//update card enum
	auto dom = ossia::init_domain(ossia::val_type::STRING);
	ossia::set_values(dom, accepted);
	mCardNode->set(ossia::net::domain_attribute{}, dom);
	mCardNode->set(ossia::net::bounding_mode_attribute{}, ossia::bounding_mode::CLIP);
}

void ProcessAudioJack::updatePortProperties(jack_port_t* port) {
	std::string name(jack_port_name(port));
	bool inPortGroup = false;

	//jack property subjects are often URIs which wouldn't work as names in the OSCQuery name space so we encode the entire
	//blob as JSON and make it a string
	RNBO::Json properties = RNBO::Json::object();

	jack_uuid_t uuid = jack_port_uuid(port);
	if (!jack_uuid_empty(uuid)) {
		jack_description_t description;
		auto cnt = jack_get_properties(uuid, &description);
		for (auto i = 0; i < cnt; i++) {
			char* pEnd = nullptr;
			auto prop = description.properties[i];
			if (prop.key == nullptr || prop.data == nullptr) {
				continue;
			}

			std::string key(prop.key);
			std::string data(prop.data);
			if (prop.type == nullptr || strcmp(prop.type, "http://www.w3.org/2001/XMLSchema#string") == 0 || strcmp(prop.type, "https://www.w3.org/2001/XMLSchema#string") == 0 || strcmp(prop.type, "text/plain") == 0) {
				properties[key] = data;
				if (PORTGROUPKEY.compare(key) == 0 && (RNBO_GRAPH_SRC_PORTGROUP.compare(data) == 0 || RNBO_GRAPH_SINK_PORTGROUP.compare(data) == 0)) {
					inPortGroup = true;
				}
			}
			else if (strcmp(prop.type, "http://www.w3.org/2001/XMLSchema#int") == 0) {
				size_t end = 0;
				int value = std::stoi(data, &end);
				if (end == data.size()) {
					properties[key] = value;
				}
			}
			else if (strcmp(prop.type, bool_property_type) == 0) {
				properties[key] = static_cast<bool>(data == "true");
			}
			else if (
					strcmp(prop.type, "http://www.w3.org/2001/XMLSchema#double") == 0||
					strcmp(prop.type, "http://www.w3.org/2001/XMLSchema#float") == 0) {
				double value = std::strtod(prop.data, &pEnd);
				if (*pEnd == 0) {
					properties[key] = value;
				}
			} else {
				std::cerr << "unhandled property type: \"" << prop.type << "\" for property with key: \"" << key << "\" treating as string" << std::endl;
				properties[key] = prop.data;
			}

		}
		if (cnt > 0) {
			jack_free_description(&description, 0);
		}
	}

	auto flags = jack_port_flags(port);
	if (flags & JackPortIsPhysical) {
		properties["physical"] = true;
		//automatically add physical io to the rnbo graph io port group if there is no other port group indicated
		if (!properties.contains(PORTGROUPKEY)) {
			properties[PORTGROUPKEY] = (flags & JackPortIsInput) != 0 ? RNBO_GRAPH_SINK_PORTGROUP : RNBO_GRAPH_SRC_PORTGROUP;
			inPortGroup = true;
		}
	}
	if (flags & JackPortIsTerminal) {
		properties["terminal"] = true;
	}

	properties["source"] = (bool)(flags & JackPortIsOutput);

	{
		std::string porttype(jack_port_type(port));
		if (porttype == std::string(JACK_DEFAULT_AUDIO_TYPE)) {
			properties["type"] = "audio";
		} else if (porttype == std::string(JACK_DEFAULT_MIDI_TYPE)) {
			properties["type"] = "midi";
		} else {
			properties["type"] = porttype;
		}
	}

	{
		auto n = mPortProps->find_child(name);
		if (n == nullptr) {
			n = mPortProps->create_child(name);
			n->set(ossia::net::description_attribute{}, "JSON key/value object indicating Jack properties for this port");
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
			n->create_parameter(ossia::val_type::STRING);
		}
		std::string j(properties.dump()); //may be empty
		n->get_parameter()->push_value(j);
	}

	{
		std::lock_guard<std::mutex> guard(mRNBOGraphPortGroupNamesMutex);
		if (inPortGroup) {
			mRNBOGraphPortGroupNames.insert(name);
		} else {
			mRNBOGraphPortGroupNames.erase(name);
		}
	}

}

bool ProcessAudioJack::createClient(bool startServer) {
	std::lock_guard<std::mutex> guard(mMutex);
	if (mJackClient == nullptr) {
		//start server
		if (startServer && mJackServer == nullptr && !createServer()) {
			std::cerr << "failed to create jack server" << std::endl;
			mAudioActiveParam->push_value(false);
			return false;
		}

		jack_status_t status;
		mJackClient = jack_client_open(CONTROL_CLIENT_NAME.c_str(), JackOptions::JackNoStartServer, &status);
		if (status == 0 && mJackClient) {
			mHasCreatedClient = true;

			mJackMidiIn = jack_port_register(mJackClient,
					"midiin",
					JACK_DEFAULT_MIDI_TYPE,
					JackPortFlags::JackPortIsInput,
					0
			);
			mResetMidiOut = jack_port_register(mJackClient,
					"graphreset",
					JACK_DEFAULT_MIDI_TYPE,
					JackPortFlags::JackPortIsOutput,
					0
			);
			clear_port_properties(mJackClient, mJackMidiIn);
			clear_port_properties(mJackClient, mResetMidiOut);

			jack_set_process_callback(mJackClient, processJackProcess, this);
			jack_set_port_rename_callback(mJackClient, processJackPortRenamed, this);
			jack_set_port_registration_callback(mJackClient, processJackPortRegistration, this);
			jack_set_port_connect_callback(mJackClient, processJackPortConnection, this);
			jack_set_xrun_callback(mJackClient, processJackXRun, this);

			mBuilder([this](ossia::net::node_base * root) {
				if (mIsRealTimeParam == nullptr) {
					auto n = mInfoNode->create_child("is_realtime");
					mIsRealTimeParam = n->create_parameter(ossia::val_type::BOOL);
					n->set(ossia::net::description_attribute{}, "indicates if jack is running in realtime mode or not");
					n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
				}
				mIsRealTimeParam->push_value(jack_is_realtime(mJackClient) != 0);
				if (mIsOwnedParam == nullptr) {
					auto n = mInfoNode->create_child("owns_server");
					mIsOwnedParam = n->create_parameter(ossia::val_type::BOOL);
					n->set(ossia::net::description_attribute{}, "indicates if the runner manages/owns the server or not");
					n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
				}
				mIsOwnedParam->push_value(mJackServer != nullptr);

				if (mCPULoadParam == nullptr) {
					auto n = mInfoNode->create_child("cpu_load");
					mCPULoadParam = n->create_parameter(ossia::val_type::FLOAT);
					n->set(ossia::net::description_attribute{}, "The current CPU load percent estimated by JACK");
					n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
				}

				if (mXRunCountParam == nullptr) {
					auto n = mInfoNode->create_child("xrun_count");
					mXRunCountParam = n->create_parameter(ossia::val_type::INT);
					n->set(ossia::net::description_attribute{}, "The count of xruns since the last server start");
					n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
				}
				mXRunCount = mXRunCountLast = 0;
				mXRunCountParam->push_value(0);

				double sr = jack_get_sample_rate(mJackClient);
				jack_nframes_t bs = jack_get_buffer_size(mJackClient);
				if (sr != mSampleRate) {
					mSampleRateParam->push_value(static_cast<float>(sr));
				}
				if (bs != mPeriodFrames) {
					mPeriodFramesParam->push_value(static_cast<int>(bs));
				}

				if (!mTransportNode) {
					auto transport = mTransportNode = root->create_child("transport");
					{
						auto n = transport->create_child("bpm");
						mTransportBPMParam = n->create_parameter(ossia::val_type::FLOAT);
						mTransportBPMParam->push_value(100.0); //default
					}

					{
						auto n = transport->create_child("position");
						auto p = n->create_parameter(ossia::val_type::FLOAT);
						n->set(ossia::net::description_attribute{}, "Seek to a new beat time position");
						n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::SET);

						p->add_callback([this](const ossia::value& val) {
							if (val.get_type() == ossia::val_type::FLOAT) {
								double beattime = static_cast<double>(val.get<float>());
								handleTransportBeatTime(beattime);
							}
						});
					}

					{
						auto n = transport->create_child("bar_beat");
						auto p = mTransportBarBeatParam = n->create_parameter(ossia::val_type::LIST);
						n->set(ossia::net::description_attribute{}, "position bar beat");
						n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
						//Reset the publish dedup cache alongside the node it guards. Deactivating removes
						//this whole subtree and reactivating builds a fresh, valueless node, so a cache
						//carried over from the previous session that happens to match the live position
						//would suppress the first push and leave the new node empty for good. Zero is a
						//safe sentinel: JACK's bar and beat are both 1-based.
						mTransportBarLast = 0;
						mTransportBeatLast = 0;
					}

					{
						auto n = transport->create_child("time_sig_available");
						n->set(ossia::net::description_attribute{},
								"whether the running jack_transport_link supports setting the time signature");
						n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
						auto p = mTransportTimeSigAvailableParam = n->create_parameter(ossia::val_type::BOOL);
						p->push_value(false);
						//Match the dedup cache to the value just pushed, for the reason in the bar_beat
						//block above: a stale `true` here would suppress the publication that the fresh
						//false node needs, hiding a working control indefinitely.
						mTransportTimeSigAvailableLast = false;
					}

					{
						auto n = transport->create_child("time_sig");
						auto p = mTransportTimeSigParam = n->create_parameter(ossia::val_type::LIST);
						//Same reset as bar_beat above. Zero is a safe sentinel: a valid meter has a
						//numerator of at least 1 and a power-of-two denominator.
						mTransportBeatsPerBarLast = 0;
						mTransportBeatTypeLast = 0;
						n->set(ossia::net::description_attribute{}, "time signature");
						n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::BI);

						p->add_callback([this](const ossia::value& val) {
							if (val.get_type() != ossia::val_type::LIST)
								return;
							try {
								auto l = val.get<std::vector<ossia::value>>();
								if (l.size() != 2) {
									std::cerr << "time signature expects 2 values, got " << l.size() << ", ignoring" << std::endl;
									return;
								}
								double beats_per_bar = 0.0, beat_type = 0.0;
								if (!ossiaValueToDouble(l[0], beats_per_bar) || !ossiaValueToDouble(l[1], beat_type)) {
									std::cerr << "time signature values must be numeric, ignoring" << std::endl;
									return;
								}
								int32_t beatsPerBar = 0, beatType = 0;
								if (!validJTLTimeSig(beats_per_bar, beat_type, beatsPerBar, beatType)) {
									std::cerr << "invalid time signature " << beats_per_bar << "/" << beat_type << ", ignoring" << std::endl;
									return;
								}
								queueJTLTimeSig(beatsPerBar, beatType);
							} catch (const std::exception& e) {
								//never silently: swallowing this is exactly what hid the panel's Int32 args
								//being read as floats, so a time signature change looked applied and went nowhere
								std::cerr << "error handling time signature: " << e.what() << std::endl;
							}
						});
					}

					{
						const std::string key("sync_transport");
						//get from config
						bool sync = jconfig_get<bool>(key).get_value_or(true);
						sync_transport.store(sync);

						auto n = transport->create_child("sync");
						n->set(ossia::net::description_attribute{}, "should the runner sync to/from jack's transport or not");
						auto p = n->create_parameter(ossia::val_type::BOOL);
						p->push_value(sync);
						p->add_callback([this, key](const ossia::value& val) {
							if (val.get_type() == ossia::val_type::BOOL) {
								auto v = val.get<bool>();
								sync_transport.store(v);
								jconfig_set(v, key);
							}
						});
					}

					{
						const std::string key("linksync_transport");
						//get from config
						bool sync = jconfig_get<bool>(key).get_value_or(true);

						auto n = transport->create_child("linksync");
						n->set(ossia::net::description_attribute{}, "should jack transport sync to link or not?");
						auto p = mTransportLinkSyncParam = n->create_parameter(ossia::val_type::BOOL);
						p->add_callback([this, key](const ossia::value& val) {
							if (val.get_type() == ossia::val_type::BOOL) {
								auto v = val.get<bool>();
								jconfig_set(v, key);
								mLinkSyncNeedsUpdate = true;
							}
						});
						p->push_value(sync);
					}

					{
						auto n = transport->create_child("linkpeers");
						n->set(ossia::net::description_attribute{}, "number of peers that link sees, -1 means unknown");
						n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
						auto p = mTransportLinkPeersParam = n->create_parameter(ossia::val_type::INT);
						p->push_value(-1);
					}

					{
						auto n = transport->create_child("rolling");
						mTransportRollingParam = n->create_parameter(ossia::val_type::BOOL);
						auto state = jack_transport_query(mJackClient, nullptr);
						bool rolling = state != jack_transport_state_t::JackTransportStopped;
						mTransportRollingLast.store(rolling);
						mTransportRollingUpdate.store(rolling);

						mTransportRollingParam->push_value(rolling);

						mTransportRollingParam->add_callback([this](const ossia::value& val) {
							if (val.get_type() == ossia::val_type::BOOL) {
								bool was = mTransportRollingLast.load();
								bool rolling = val.get<bool>();
								if (was != rolling) {
									mTransportRollingLast.store(rolling);
									if (rolling) {
										jack_transport_start(mJackClient);
									} else {
										jack_transport_stop(mJackClient);
									}
								}
							}
						});
					}
				}

				buildLinkAudioNodes(root);

				//set property change callback, if we can
				{
					//try to get our uuid, if we can get it, we set the property and property callback
					char * uuids;
					if ((uuids = jack_get_uuid_for_client_name(mJackClient, jack_get_client_name(mJackClient))) != nullptr
							&& jack_uuid_parse(uuids, &mJackClientUUID) == 0) {
						jack_set_property_change_callback(mJackClient, ProcessAudioJack::jackPropertyChangeCallback, this);

						//find the current bpm
						jack_description_t * descriptions = nullptr;
						auto cnt = jack_get_all_properties(&descriptions);
						jack_uuid_t transportClient = 0;
						if (cnt > 0) {
							for (auto i = 0; i < cnt; i++) {
								auto des = descriptions[i];
								for (auto j = 0; j < des.property_cnt; j++) {
									auto prop = des.properties[j];
									//find bpm key and attempt to convert data to double
									if (bpm_property_key.compare(prop.key) == 0) {
										char* pEnd = nullptr;
										//using floats because ossia doesn't do double
										float bpm = static_cast<float>(std::strtod(prop.data, &pEnd));
										if (*pEnd == 0) {
											transportClient = des.subject;
											//update all the values
											mTransportBPMPropLast.store(bpm);
											mTransportBPMParam->push_value(bpm);
											mTransportBPMLast = bpm;
										}
									} else if (linksync_property_key.compare(prop.key) == 0) {
											transportClient = des.subject;
									} else if (osc_port_property_key.compare(prop.key) == 0) {
											//jack_transport_link was already up when we started, so no
											//property-change notification is coming for its port key
											transportClient = des.subject;
											mJTLPortNeedsRead.store(true);
									}
								}
								jack_free_description(&des, 0);
							}
							jack_free(descriptions);
						}
						mTransportClientUUID.store(transportClient);
					}
				}
			});

			jack_activate(mJackClient);

			updatePorts();

			//sync Link Audio state (availability/channels/counts/slots) once the client is up
			mLinkAudioNeedsSync.store(true);

			{
				const char ** ports;
				if ((ports = jack_get_ports(mJackClient, NULL, JACK_DEFAULT_MIDI_TYPE, JackPortIsPhysical)) != NULL) {
					for (auto ptr = ports; *ptr != nullptr; ptr++) {
						connectToMidiIf(jack_port_by_name(mJackClient, *ptr));
					}
					jack_free(ports);
				}
			}

		}
	}
	bool active = mJackClient != nullptr;
	mAudioActiveParam->push_value(active);
	if (active) {
		mRecordNode->open();
	}
	return active;
}

void ProcessAudioJack::jackPropertyChangeCallback(jack_uuid_t subject, const char *key, jack_property_change_t change, void *arg) {
	reinterpret_cast<ProcessAudioJack *>(arg)->jackPropertyChangeCallback(subject, key, change);
}

void ProcessAudioJack::xrun() {
	mXRunCount.fetch_add(1, std::memory_order_relaxed);
}

void ProcessAudioJack::jackPropertyChangeCallback(jack_uuid_t subject, const char *key, jack_property_change_t change) {
	const std::array<std::string, 2> true_values = {"true", "1"};

	//is it a port?
	{
		std::lock_guard<std::mutex> guard(mPortUUIDToNameMutex);
		auto it = mPortUUIDToName.find(subject);
		if (it != mPortUUIDToName.end()) {
			mPortPropertyUpdates.insert(it->second);
			mPortPropertyPoll = steady_clock::now() + port_poll_timeout;
			return;
		}
	}

	//"Every property for this subject was removed", which is what a client disconnecting produces.
	//jack/metadata.h documents that as a null key, but jackd marshals a server-side NULL through a
	//fixed char buffer, so what actually arrives over the wire is the empty string -- accept both,
	//and note that std::string::compare(const char *) on nullptr would be undefined behaviour.
	const bool all_keys = key == nullptr || *key == '\0';
	bool key_match = !all_keys && (bpm_property_key.compare(key) == 0 || linksync_property_key.compare(key) == 0 || linknumpeers_property_key.compare(key) == 0);
	jack_uuid_t transportClient = mTransportClientUUID.load();

	//update the client uuid in case we don't already have it
	if (key_match && !jack_uuid_empty(subject)) {
		auto newId = change == jack_property_change_t::PropertyDeleted ? 0 : subject;
		if (newId != transportClient) {
			transportClient = newId;
			mTransportClientUUID.store(newId);
			mLinkSyncNeedsUpdate = true;
			//the transport client (jack_transport_link) appeared or went away, re-evaluate Link Audio
			mLinkAudioNeedsSync.store(true);
		}
	}

	//The master link/enabled key is the one Link setting still carried by metadata; it's read back in
	//the sync pass.
	if (!all_keys && link_enabled_key.compare(key) == 0) {
		mLinkAudioNeedsSync.store(true);
	}

	//jack_transport_link's OSC port appeared or changed. This is the whole discovery protocol for
	//the Link Audio bridge: because JACK wipes a client's properties on disconnect, jtl re-setting
	//this key on every startup always produces a notification even when the port is identical, and
	//that notification is what tells us to register as a listener again.
	if (!all_keys && osc_port_property_key.compare(key) == 0) {
		if (change != jack_property_change_t::PropertyDeleted && !jack_uuid_empty(subject) && subject != transportClient) {
			transportClient = subject;
			mTransportClientUUID.store(subject);
			mLinkSyncNeedsUpdate = true;
		}
		//on a delete the read below simply fails, which drops the endpoint
		mJTLPortNeedsRead.store(true);
		mLinkAudioNeedsSync.store(true);
	}

	//jack_transport_link went away: a disconnecting client has all of its properties removed at once.
	if (all_keys && !jack_uuid_empty(subject) && subject == transportClient) {
		mJTLPortNeedsRead.store(true);
		mLinkAudioNeedsSync.store(true);
	}

	//if the subject is 'all' or matches the bpm subject
	if (!jack_uuid_empty(transportClient) && (jack_uuid_empty(subject) || subject == transportClient)) {
		//if the key is 'all' or matches the bpm key and it isn't a delete
		//grab the info
		if (all_keys || key_match) {
			if (change != jack_property_change_t::PropertyDeleted) {
				auto with_property = [transportClient](const std::string& key, std::function<void(const char * values, const char * types)> fn) {
					char * values = nullptr;
					char * types = nullptr;
					if (0 == jack_get_property(transportClient, key.c_str(), &values, &types)) {
						try {
							fn(values, types);
						} catch (std::runtime_error& e) {
							std::cerr << "exception processing jack property " << key << " : " << e.what() << std::endl;
						}
					}
					//free
					if (values)
						jack_free(values);
					if (types)
						jack_free(types);
				};

				with_property(bpm_property_key, [this](const char * values, const char * types) {
					//convert to double and store if success
					char* pEnd = nullptr;
					float bpm = static_cast<float>(std::strtod(values, &pEnd));
					if (*pEnd == 0) {
						mTransportBPMPropLast.store(bpm);
					}
				});

				with_property(linksync_property_key, [this, true_values](const char * values, const char * types) {
					bool v = std::find(true_values.begin(), true_values.end(), values) != true_values.end();
					if (!mTransportLinkSyncParam || (mTransportLinkSyncParam->value().get_type() == ossia::val_type::BOOL && mTransportLinkSyncParam->value().get<bool>() != v)) {
						mLinkSyncNeedsUpdate = true;
					}
				});

				with_property(linknumpeers_property_key, [this](const char * values, const char * types) {
					std::size_t pos;
					int cnt = static_cast<int>(std::stoi(values, &pos));
					if (pos >= std::strlen(values)) {
						mTransportLinkPeersParam->push_value(cnt);
					} else {
						std::cerr << "property " << linknumpeers_property_key << " value isn't in expected format" << std::endl;
					}
				});
			}
		}
	}
}

bool ProcessAudioJack::readTransportProperty(jack_uuid_t subject, const std::string& key, std::string& out) {
	char * values = nullptr;
	char * types = nullptr;
	bool ok = false;
	if (!jack_uuid_empty(subject) && 0 == jack_get_property(subject, key.c_str(), &values, &types)) {
		out = values ? std::string(values) : std::string();
		ok = true;
	}
	if (values)
		jack_free(values);
	if (types)
		jack_free(types);
	return ok;
}

void ProcessAudioJack::queueJTLCommand(std::string packet) {
	if (packet.empty())
		return;
	std::lock_guard<std::mutex> guard(mJTLCommandMutex);
	mJTLPendingCommands.push_back(std::move(packet));
}

//caller is expected to have already validated beatsPerBar/beatType with validJTLTimeSig
void ProcessAudioJack::queueJTLTimeSig(int32_t beatsPerBar, int32_t beatType) {
	queueJTLCommand(jtlMessage(jtl_timesig_address, [beatsPerBar, beatType](oscpack::OutboundPacketStream& p) {
		p << beatsPerBar << beatType;
	}));
}

bool ProcessAudioJack::flushJTLCommands() {
	std::vector<std::string> commands;
	{
		std::lock_guard<std::mutex> guard(mJTLCommandMutex);
		std::swap(commands, mJTLPendingCommands);
	}
	//no endpoint means jack_transport_link isn't there to command; drop rather than queue for a
	//future that may never come with a state we can no longer vouch for
	if (commands.empty() || !mJTLSender)
		return false;
	for (auto& c: commands)
		mJTLSender->send(c);
	return true;
}

void ProcessAudioJack::unregisterJTLListener() {
	if (mJTLSender) {
		mJTLSender->send(jtlStringsMessage(jtl_listeners_del_address,
					{ "127.0.0.1:" + std::to_string(oscquery_osc_port) }));
		mJTLSender.reset();
	}
	mJTLPort = 0;
	{
		std::lock_guard<std::mutex> guard(mJTLCommandMutex);
		mJTLPendingCommands.clear();
	}
	//jack_transport_link is gone, so anything we sent it went with it. A set's slots stay desired
	//and get re-applied against whatever endpoint comes back.
	{
		std::lock_guard<std::mutex> guard(mLinkAudioDesiredMutex);
		mLinkAudioDesiredSent = false;
	}
}

//main thread only (processEvents)
void ProcessAudioJack::updateJTLEndpoint(std::chrono::time_point<std::chrono::steady_clock> now) {
	bool doRead = mJTLPortNeedsRead.exchange(false);

	//Belt and braces: while we have no endpoint, look for the port key on a timer as well. The whole
	//bridge now hangs off metadata notification semantics, so it's worth not depending on them alone.
	if (!doRead && mJTLPort == 0 && mJTLDiscoverNext < now) {
		mJTLDiscoverNext = now + jtl_discover_period;
		doRead = true;
		//Re-resolve jack_transport_link's uuid by name, even when we already hold one: a uuid left
		//over from a previous jtl instance would otherwise make every read below fail forever and
		//leave this fallback unable to find the new one on its own.
		if (mJackClient) {
			char * uuids = jack_get_uuid_for_client_name(mJackClient, linkaudio_transport_client_name.c_str());
			if (uuids) {
				jack_uuid_t u = 0;
				if (jack_uuid_parse(uuids, &u) == 0 && u != mTransportClientUUID.load()) {
					mTransportClientUUID.store(u);
					mLinkSyncNeedsUpdate = true;
				}
				jack_free(uuids);
			}
		}
	}

	if (doRead) {
		int port = 0;
		std::string s;
		if (readTransportProperty(mTransportClientUUID.load(), osc_port_property_key, s)) {
			try {
				std::size_t pos = 0;
				int p = std::stoi(s, &pos);
				if (pos == s.size() && p > 0 && p <= 65535)
					port = p;
				else
					std::cerr << "property " << osc_port_property_key << " value isn't in expected format" << std::endl;
			} catch (...) {
				std::cerr << "property " << osc_port_property_key << " value isn't in expected format" << std::endl;
			}
		}

		if (port != mJTLPort) {
			mJTLSender.reset();
			mJTLPort = port;
			//A different endpoint is a different jack_transport_link process, which knows nothing of
			//what we sent the last one. Re-arm the loaded set's arrangement so applyLinkAudioDesired
			//sends it again (and re-arms its connections) once the new endpoint is usable.
			{
				std::lock_guard<std::mutex> guard(mLinkAudioDesiredMutex);
				mLinkAudioDesiredSent = false;
				mLinkAudioDesiredConverged = false;
			}
			if (mJTLPort) {
				try {
					mJTLSender = std::make_unique<JTLCommandSender>("127.0.0.1", mJTLPort);
				} catch (const std::exception& e) {
					std::cerr << "failed to create jack_transport_link osc sender: " << e.what() << std::endl;
					//leave mJTLPort clear so the discovery poll retries
					mJTLPort = 0;
				}
			}
			//register at once on a new endpoint; the periodic re-send below is only recovery
			mJTLRegisterNext = now;
			if (!mJTLPort) {
				//jack_transport_link is gone: forget its state so availability goes false and both
				//slot lists clear
				std::lock_guard<std::mutex> guard(mLinkAudioStateMutex);
				mLinkAudioState = LinkAudioState();
			}
			mLinkAudioNeedsSync.store(true);
		}
	}

	if (mJTLSender && mJTLRegisterNext <= now) {
		mJTLRegisterNext = now + jtl_register_period;
		//Idempotent on jack_transport_link, which answers every add with a full snapshot even when
		//the entry was already registered -- which is exactly what repopulates our subtree when
		//*we* restarted and jtl did not.
		queueJTLCommand(jtlStringsMessage(jtl_listeners_add_address,
					{ "127.0.0.1:" + std::to_string(oscquery_osc_port) }));
	}
}

void ProcessAudioJack::handleLinkTransportOSC(const std::string& addr, const ossia::value& val) {
	//Runs on the thread that polls the network context, with the ossia context mutex held, so it
	//must not touch the node tree -- reconcileLinkAudio*Slots create and remove nodes. Record the
	//value and flag a sync; processEvents does the tree work on the main thread.
	static const std::string timesig_addr("/jacklink/state/transport/timesig");
	if (addr == timesig_addr) {
		//jtl sends its two int args as a LIST, same shape as everything else with >1 arg
		if (val.get_type() != ossia::val_type::LIST)
			return;
		auto l = val.get<std::vector<ossia::value>>();
		if (l.size() != 2)
			return;
		auto asInt = [](const ossia::value& v, int32_t& out) {
			switch (v.get_type()) {
				case ossia::val_type::INT: out = v.get<int>(); return true;
				case ossia::val_type::FLOAT: out = static_cast<int32_t>(v.get<float>()); return true;
				default: return false;
			}
		};
		int32_t beatsPerBar = 0, beatType = 0;
		if (!asInt(l[0], beatsPerBar) || !asInt(l[1], beatType))
			return;
		{
			std::lock_guard<std::mutex> guard(mTransportTimeSigMutex);
			mTransportTimeSigState.beatsPerBar = beatsPerBar;
			mTransportTimeSigState.beatType = beatType;
		}
		mTransportTimeSigSeenMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
		mTransportTimeSigNeedsSync.store(true);
		return;
	}

	static const std::string prefix("/jacklink/state/audio/");
	if (addr.size() <= prefix.size() || addr.compare(0, prefix.size(), prefix) != 0)
		return;
	const std::string topic = addr.substr(prefix.size());

	//create_any hands an OSC `i` over as INT, and T/F as BOOL while 1/0 arrive as INT, so accept
	//both shapes for numbers and for booleans.
	auto asString = [&val](std::string& out) {
		if (val.get_type() != ossia::val_type::STRING)
			return false;
		out = val.get<std::string>();
		return true;
	};
	auto asFloat = [&val](float& out) {
		switch (val.get_type()) {
			case ossia::val_type::FLOAT: out = val.get<float>(); return true;
			case ossia::val_type::INT: out = static_cast<float>(val.get<int>()); return true;
			default: return false;
		}
	};
	auto asBool = [&val](bool& out) {
		switch (val.get_type()) {
			case ossia::val_type::BOOL: out = val.get<bool>(); return true;
			case ossia::val_type::INT: out = val.get<int>() != 0; return true;
			default: return false;
		}
	};

	bool handled = false;
	{
		std::lock_guard<std::mutex> guard(mLinkAudioStateMutex);
		if (topic == "available") {
			handled = asBool(mLinkAudioState.available);
		} else if (topic == "channels") {
			handled = asString(mLinkAudioState.channelsJson);
		} else if (topic == "peer-name") {
			handled = asString(mLinkAudioState.peerName);
		} else if (topic == "latency") {
			handled = asFloat(mLinkAudioState.latencyMs);
		} else if (topic == "sync-to-incoming") {
			handled = asBool(mLinkAudioState.syncToIncoming);
		} else if (topic == "sinks") {
			handled = asString(mLinkAudioState.sinksJson);
		} else if (topic == "sources") {
			handled = asString(mLinkAudioState.sourcesJson);
		} else if (topic == "source-status") {
			handled = asString(mLinkAudioState.sourceStatusJson);
		}
		//capture-latency / playback-latency and their -auto forms are part of jack_transport_link's
		//state push but the runner exposes no nodes for them, so they're accepted and ignored.
	}
	if (handled)
		mLinkAudioNeedsSync.store(true);
}

//build the always-present /rnbo/jack/link/audio subtree; expects to be holding the build mutex
void ProcessAudioJack::buildLinkAudioNodes(ossia::net::node_base * root) {
	if (mLinkNode)
		return;

	mLinkNode = root->create_child("link");
	{
		auto n = mLinkNode->create_child("enabled");
		n->set(ossia::net::description_attribute{}, "Join the Ableton Link session. When false, peers don't see this device and tempo sync + Link Audio are inactive; the runner still keeps its local JACK transport (default true)");
		mLinkEnabledParam = n->create_parameter(ossia::val_type::BOOL);
		mLinkEnabledParam->push_value(true);
		mLinkEnabledParam->add_callback([this](const ossia::value& val) {
			if (val.get_type() == ossia::val_type::BOOL) {
				mLinkEnabledWrite.store(val.get<bool>());
				mLinkEnabledNeedsWrite.store(true);
			}
		});
	}
	auto audio = mLinkAudioNode = mLinkNode->create_child("audio");

	{
		auto n = audio->create_child("available");
		n->set(ossia::net::description_attribute{}, "true when jack_transport_link is running with Link Audio enabled");
		n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
		mLinkAudioAvailableParam = n->create_parameter(ossia::val_type::BOOL);
		mLinkAudioAvailableParam->push_value(false);
	}
	{
		auto n = audio->create_child("channels");
		n->set(ossia::net::description_attribute{}, "JSON array of discovered Link Audio peers and their channels");
		n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
		mLinkAudioChannelsParam = n->create_parameter(ossia::val_type::STRING);
		mLinkAudioChannelsParam->push_value(std::string("[]"));
	}
	{
		auto n = audio->create_child("peer_name");
		n->set(ossia::net::description_attribute{}, "Link peer name broadcast by this device (identifies it in Ableton Live and to other Link peers); reads the effective name, write empty to revert to the hostname");
		mLinkAudioPeerNameParam = n->create_parameter(ossia::val_type::STRING);
		mLinkAudioPeerNameParam->push_value(std::string(""));
		mLinkAudioPeerNameParam->add_callback([this](const ossia::value& val) {
			if (val.get_type() == ossia::val_type::STRING) {
				//an empty name is legal here and means "revert to the hostname"; the metadata path
				//had to express that as a property *removal*, because JACK disallows empty values
				queueJTLCommand(jtlStringsMessage(jtl_peer_name_address, { val.get<std::string>() }));
			}
		});
	}
	{
		auto n = audio->create_child("latency_ms");
		n->set(ossia::net::description_attribute{}, "Link Audio receiver playout buffer in milliseconds (converted to beats at the current tempo); range 0-2000, default 100");
		mLinkAudioLatencyMsParam = n->create_parameter(ossia::val_type::FLOAT);
		auto dom = ossia::init_domain(ossia::val_type::FLOAT);
		dom.set_min(0.0);
		dom.set_max(2000.0);
		n->set(ossia::net::domain_attribute{}, dom);
		n->set(ossia::net::bounding_mode_attribute{}, ossia::bounding_mode::CLIP);
		mLinkAudioLatencyMsParam->push_value(100.0f);
		mLinkAudioLatencyMsParam->add_callback([this](const ossia::value& val) {
			if (val.get_type() == ossia::val_type::FLOAT) {
				const float v = val.get<float>();
				queueJTLCommand(jtlMessage(jtl_latency_address,
							[v](oscpack::OutboundPacketStream& p) { p << v; }));
			}
		});
	}
	{
		auto n = audio->create_child("sync_to_incoming");
		n->set(ossia::net::description_attribute{}, "Sync to Incoming Audio: when true, delay the local transport timeline by the receive buffer so transport-locked generators align with incoming audio; when false the transport runs live. Incoming audio is always buffered/audible regardless (default false)");
		mLinkAudioSyncToIncomingParam = n->create_parameter(ossia::val_type::BOOL);
		mLinkAudioSyncToIncomingParam->push_value(false);
		mLinkAudioSyncToIncomingParam->add_callback([this](const ossia::value& val) {
			if (val.get_type() == ossia::val_type::BOOL) {
				const bool v = val.get<bool>();
				queueJTLCommand(jtlMessage(jtl_sync_to_incoming_address,
							[v](oscpack::OutboundPacketStream& p) { p << v; }));
			}
		});
	}

	//sources: add/remove take an identity so an OSC client never needs a slot key; order takes
	//keys because that's what the per-slot nodes under `list` are named.
	auto sources = audio->create_child("sources");
	{
		auto n = sources->create_child("add");
		n->set(ossia::net::description_attribute{}, "append a source: [peer, channel], matched exactly against an advertised Link Audio channel");
		n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::SET);
		auto p = n->create_parameter(ossia::val_type::LIST);
		p->add_callback([this](const ossia::value& val) {
			if (val.get_type() != ossia::val_type::LIST)
				return;
			auto l = val.get<std::vector<ossia::value>>();
			if (l.size() < 2 || l[0].get_type() != ossia::val_type::STRING || l[1].get_type() != ossia::val_type::STRING)
				return;
			auto peer = l[0].get<std::string>();
			auto channel = l[1].get<std::string>();
			if (channel.empty())
				return;
			{
				//read-only use of the cache: skip a request jack_transport_link would reject anyway
				std::lock_guard<std::mutex> guard(mMutex);
				for (auto& s: mLinkAudioSourceSlots) {
					if (s.peer == peer && s.channel == channel)
						return; //already present
				}
			}
			linkAudioUserTookOver();
			queueJTLCommand(jtlStringsMessage(jtl_source_add_address, { peer, channel }));
		});
	}
	{
		auto n = sources->create_child("remove");
		n->set(ossia::net::description_attribute{}, "remove a source: [peer, channel] or [key]");
		n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::SET);
		auto p = n->create_parameter(ossia::val_type::LIST);
		p->add_callback([this](const ossia::value& val) {
			//jack_transport_link's source/remove takes (peer, channel) or a bare slot key, so
			//accept both here and let the identity go through unchanged. A one-argument message
			//can arrive as a single-entry list or, depending on how it was sent, as a bare string.
			std::vector<std::string> args;
			if (val.get_type() == ossia::val_type::STRING) {
				args.push_back(val.get<std::string>());
			} else if (val.get_type() == ossia::val_type::LIST) {
				for (auto& v: val.get<std::vector<ossia::value>>()) {
					if (v.get_type() != ossia::val_type::STRING)
						return;
					args.push_back(v.get<std::string>());
				}
			} else {
				return;
			}
			//more than a (peer, channel) pair is a request we don't understand
			if (args.empty() || args.size() > 2 || args[0].empty())
				return;
			if (args.size() == 2 && args[1].empty())
				return;
			linkAudioUserTookOver();
			queueJTLCommand(jtlStringsMessage(jtl_source_remove_address, args));
		});
	}
	{
		auto n = sources->create_child("reset_dropouts");
		n->set(ossia::net::description_attribute{}, "bang to zero the dropout count of every source, so the counts read as \"dropouts since I changed a setting\"");
		n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::SET);
		auto p = n->create_parameter(ossia::val_type::IMPULSE);
		p->add_callback([this](const ossia::value&) {
			//no argument = every source
			queueJTLCommand(jtlStringsMessage(jtl_source_reset_dropouts_address, {}));
		});
	}
	{
		auto n = sources->create_child("order");
		n->set(ossia::net::description_attribute{}, "display order of the sources, as a list of slot keys");
		mLinkAudioSourcesOrderParam = n->create_parameter(ossia::val_type::LIST);
		//quiet: buildLinkAudioNodes runs with mMutex held (createClient), and the write
		//callback below takes it
		mLinkAudioSourcesOrderParam->push_value_quiet(std::vector<ossia::value>());
		mLinkAudioSourcesOrderParam->add_callback([this](const ossia::value& val) {
			if (val.get_type() != ossia::val_type::LIST)
				return;
			//jack_transport_link's order command puts the slots we name first, in the given order,
			//and leaves anything we omit at the end -- so pass the keys straight through and let it
			//decide, rather than reordering a local copy.
			std::vector<std::string> keys;
			for (auto& v: val.get<std::vector<ossia::value>>()) {
				if (v.get_type() == ossia::val_type::STRING)
					keys.push_back(v.get<std::string>());
			}
			linkAudioUserTookOver();
			queueJTLCommand(jtlStringsMessage(jtl_sources_order_address, keys));
		});
	}
	//per-slot nodes hang off `list`, keyed by slot key, so nothing has to distinguish a key from
	//the command nodes above it (see reconcileLinkAudioSourceSlots)
	mLinkAudioSourceListNode = sources->create_child("list");

	auto sinks = audio->create_child("sinks");
	{
		auto n = sinks->create_child("add");
		n->set(ossia::net::description_attribute{}, "append a sink with this name, announced to the Link session; must be non-empty and unused");
		n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::SET);
		auto p = n->create_parameter(ossia::val_type::STRING);
		p->add_callback([this](const ossia::value& val) {
			if (val.get_type() != ossia::val_type::STRING)
				return;
			auto name = val.get<std::string>();
			if (name.empty())
				return;
			{
				//read-only use of the cache: skip a request jack_transport_link would reject anyway
				std::lock_guard<std::mutex> guard(mMutex);
				for (auto& s: mLinkAudioSinkSlots) {
					if (s.nameValue == name)
						return;
				}
			}
			linkAudioUserTookOver();
			queueJTLCommand(jtlStringsMessage(jtl_sink_add_address, { name }));
		});
	}
	{
		auto n = sinks->create_child("remove");
		n->set(ossia::net::description_attribute{}, "remove the sink with this name");
		n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::SET);
		auto p = n->create_parameter(ossia::val_type::STRING);
		p->add_callback([this](const ossia::value& val) {
			if (val.get_type() != ossia::val_type::STRING)
				return;
			auto name = val.get<std::string>();
			if (name.empty())
				return;
			//jack_transport_link's findSink matches a name first and then a key, so this accepts
			//either
			linkAudioUserTookOver();
			queueJTLCommand(jtlStringsMessage(jtl_sink_remove_address, { name }));
		});
	}
	{
		auto n = sinks->create_child("order");
		n->set(ossia::net::description_attribute{}, "display order of the sinks, as a list of slot keys");
		mLinkAudioSinksOrderParam = n->create_parameter(ossia::val_type::LIST);
		//quiet: buildLinkAudioNodes runs with mMutex held (createClient), and the write
		//callback below takes it
		mLinkAudioSinksOrderParam->push_value_quiet(std::vector<ossia::value>());
		mLinkAudioSinksOrderParam->add_callback([this](const ossia::value& val) {
			if (val.get_type() != ossia::val_type::LIST)
				return;
			std::vector<std::string> keys;
			for (auto& v: val.get<std::vector<ossia::value>>()) {
				if (v.get_type() == ossia::val_type::STRING)
					keys.push_back(v.get<std::string>());
			}
			linkAudioUserTookOver();
			queueJTLCommand(jtlStringsMessage(jtl_sinks_order_address, keys));
		});
	}
	mLinkAudioSinkListNode = sinks->create_child("list");
}

//create/remove per-slot source nodes so they match the given keys (in display order);
//expects to be holding the build mutex
void ProcessAudioJack::reconcileLinkAudioSourceSlots(const std::vector<std::string>& keys) {
	if (!mLinkAudioSourceListNode)
		return;

	//index the existing slots by key so surviving slots keep their nodes (and their parameter
	//values, so nothing re-triggers a write callback)
	std::map<std::string, LinkAudioSourceSlot> existing;
	for (auto& s: mLinkAudioSourceSlots)
		existing.emplace(s.key, s);

	std::set<std::string> wanted(keys.begin(), keys.end());
	for (auto& [key, slot]: existing) {
		if (!wanted.count(key))
			mLinkAudioSourceListNode->remove_child(key);
	}

	std::vector<LinkAudioSourceSlot> next;
	next.reserve(keys.size());
	for (auto& key: keys) {
		auto it = existing.find(key);
		if (it != existing.end()) {
			next.push_back(it->second);
			continue;
		}
		auto slotNode = mLinkAudioSourceListNode->create_child(key);
		LinkAudioSourceSlot slot;
		slot.key = key;
		{
			auto n = slotNode->create_child("peer");
			n->set(ossia::net::description_attribute{}, "Link peer name this source subscribes to (exact match)");
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
			slot.peerParam = n->create_parameter(ossia::val_type::STRING);
		}
		{
			auto n = slotNode->create_child("channel");
			n->set(ossia::net::description_attribute{}, "Link Audio channel name this source subscribes to (exact match)");
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
			slot.channelParam = n->create_parameter(ossia::val_type::STRING);
		}
		{
			auto n = slotNode->create_child("buffered_ms");
			n->set(ossia::net::description_attribute{}, "milliseconds of audio currently buffered ahead of playout");
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
			slot.buffered_ms = n->create_parameter(ossia::val_type::FLOAT);
		}
		{
			auto n = slotNode->create_child("dropouts");
			n->set(ossia::net::description_attribute{}, "cumulative buffer-underrun (dropout) count since this source started");
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
			slot.dropouts = n->create_parameter(ossia::val_type::INT);
		}
		{
			auto n = slotNode->create_child("arrival_offset_ms");
			n->set(ossia::net::description_attribute{}, "measured delay between the live beat and the beat the newest arrived buffer begins at. latency_ms has to exceed this for anything to play, so this is the number to compare against when a source needs an unexpectedly large buffer");
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
			slot.arrival_offset_ms = n->create_parameter(ossia::val_type::FLOAT);
		}
		{
			auto n = slotNode->create_child("jitter_ms");
			n->set(ossia::net::description_attribute{}, "estimated network jitter (ms), smoothed inter-arrival deviation");
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
			slot.jitter_ms = n->create_parameter(ossia::val_type::FLOAT);
		}
		{
			auto n = slotNode->create_child("connected");
			n->set(ossia::net::description_attribute{}, "true when this source is bound to a live peer/channel");
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
			slot.connected = n->create_parameter(ossia::val_type::BOOL);
		}
		{
			auto n = slotNode->create_child("receiving");
			n->set(ossia::net::description_attribute{}, "true while this source is actually rendering received audio. Connected but not receiving means it is subscribed yet producing pure silence — usually a playout buffer (latency_ms) too small to cover the network's arrival delay, which the dropout count can't report");
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
			slot.receiving = n->create_parameter(ossia::val_type::BOOL);
		}
		{
			auto n = slotNode->create_child("reset_dropouts");
			n->set(ossia::net::description_attribute{}, "bang to zero this source's dropout count");
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::SET);
			auto p = n->create_parameter(ossia::val_type::IMPULSE);
			p->add_callback([this, key](const ossia::value&) {
				queueJTLCommand(jtlStringsMessage(jtl_source_reset_dropouts_address, { key }));
			});
		}
		next.push_back(slot);
	}
	mLinkAudioSourceSlots = std::move(next);
}

//create/remove per-slot sink nodes so they match the given keys (in display order);
//expects to be holding the build mutex
void ProcessAudioJack::reconcileLinkAudioSinkSlots(const std::vector<std::string>& keys) {
	if (!mLinkAudioSinkListNode)
		return;

	std::map<std::string, LinkAudioSinkSlot> existing;
	for (auto& s: mLinkAudioSinkSlots)
		existing.emplace(s.key, s);

	std::set<std::string> wanted(keys.begin(), keys.end());
	for (auto& [key, slot]: existing) {
		if (!wanted.count(key))
			mLinkAudioSinkListNode->remove_child(key);
	}

	std::vector<LinkAudioSinkSlot> next;
	next.reserve(keys.size());
	for (auto& key: keys) {
		auto it = existing.find(key);
		if (it != existing.end()) {
			next.push_back(it->second);
			continue;
		}
		auto slotNode = mLinkAudioSinkListNode->create_child(key);
		LinkAudioSinkSlot slot;
		slot.key = key;
		{
			auto n = slotNode->create_child("name");
			n->set(ossia::net::description_attribute{}, "name announced to the Link session for this outgoing channel; writing renames it (which also re-registers its JACK ports)");
			slot.name = n->create_parameter(ossia::val_type::STRING);
			slot.name->add_callback([this, key](const ossia::value& val) {
				if (val.get_type() != ossia::val_type::STRING)
					return;
				auto name = val.get<std::string>();
				if (name.empty())
					return;
				{
					//read-only uses of the cache: reject a collision, and a rename to the name the
					//slot already has, so we don't send something jack_transport_link will discard
					std::lock_guard<std::mutex> guard(mMutex);
					bool found = false;
					for (auto& s: mLinkAudioSinkSlots) {
						if (s.key != key && s.nameValue == name)
							return;
						if (s.key == key) {
							if (s.nameValue == name)
								return;
							found = true;
						}
					}
					if (!found)
						return;
				}
				//a rename is a slot edit like any other: the live arrangement is the user's from
				//here, or the loaded set's would be re-sent over the top of it and revert them
				linkAudioUserTookOver();
				queueJTLCommand(jtlStringsMessage(jtl_sink_rename_address, { key, name }));
			});
		}
		next.push_back(slot);
	}
	mLinkAudioSinkSlots = std::move(next);
}

//push the Link Audio state jack_transport_link last sent us into the OSCQuery subtree.
//Only pushes on actual change (quiet, so it never re-triggers the command callbacks).
//expects to be holding the build mutex
void ProcessAudioJack::syncLinkAudioFromState() {
	if (!mLinkAudioNode)
		return;

	auto pushStringIfChanged = [](ossia::net::parameter_base * p, const std::string& v) {
		if (!p)
			return;
		auto cur = p->value();
		if (cur.get_type() == ossia::val_type::STRING && cur.get<std::string>() == v)
			return;
		p->push_value_quiet(v);
	};
	auto pushIntIfChanged = [](ossia::net::parameter_base * p, int v) {
		if (!p)
			return;
		auto cur = p->value();
		if (cur.get_type() == ossia::val_type::INT && cur.get<int>() == v)
			return;
		p->push_value_quiet(v);
	};
	auto pushListIfChanged = [](ossia::net::parameter_base * p, const std::vector<ossia::value>& v) {
		if (!p)
			return;
		auto cur = p->value();
		if (cur.get_type() == ossia::val_type::LIST && cur.get<std::vector<ossia::value>>() == v)
			return;
		p->push_value_quiet(v);
	};
	auto pushFloatIfChanged = [](ossia::net::parameter_base * p, float v) {
		if (!p)
			return;
		auto cur = p->value();
		if (cur.get_type() == ossia::val_type::FLOAT && cur.get<float>() == v)
			return;
		p->push_value_quiet(v);
	};
	auto pushBoolIfChanged = [](ossia::net::parameter_base * p, bool v) {
		if (!p)
			return;
		auto cur = p->value();
		if (cur.get_type() == ossia::val_type::BOOL && cur.get<bool>() == v)
			return;
		p->push_value_quiet(v);
	};

	LinkAudioState state;
	{
		std::lock_guard<std::mutex> guard(mLinkAudioStateMutex);
		state = mLinkAudioState;
	}
	//Both halves are needed: an endpoint to talk to at all, and jack_transport_link telling us Link
	//Audio is actually on. It can run with Link Audio disabled (-A), and over OSC there is no
	//"the channels key isn't readable" tell to infer that from.
	bool available = mJTLPort != 0 && state.available;

	//master Link on/off: still JACK metadata, and independent of Link Audio availability (jtl
	//publishes it whenever it's running), so read it before the availability early-return below.
	jack_uuid_t tc = mTransportClientUUID.load();
	if (!jack_uuid_empty(tc)) {
		std::string linkEnabledStr;
		if (readTransportProperty(tc, link_enabled_key, linkEnabledStr))
			pushBoolIfChanged(mLinkEnabledParam, linkEnabledStr == "true" || linkEnabledStr == "1");
	}

	{
		auto cur = mLinkAudioAvailableParam ? mLinkAudioAvailableParam->value() : ossia::value();
		bool curb = cur.get_type() == ossia::val_type::BOOL ? cur.get<bool>() : false;
		if (curb != available && mLinkAudioAvailableParam)
			mLinkAudioAvailableParam->push_value_quiet(available);
	}

	if (!available) {
		pushStringIfChanged(mLinkAudioChannelsParam, "[]");
		pushListIfChanged(mLinkAudioSourcesOrderParam, {});
		pushListIfChanged(mLinkAudioSinksOrderParam, {});
		reconcileLinkAudioSourceSlots({});
		reconcileLinkAudioSinkSlots({});
		//Forget what we last saw, but don't call it a change: Link Audio going away is not a user
		//editing the arrangement, and it must not mark the loaded set dirty. Any desired setup stays
		//pending for whenever jack_transport_link comes back.
		mLinkAudioSetupLastSends.clear();
		mLinkAudioSetupLastReceives.clear();
		{
			std::lock_guard<std::mutex> guard(mLinkAudioDesiredMutex);
			mLinkAudioSawUnavailable = true;
		}
		return;
	}

	pushStringIfChanged(mLinkAudioChannelsParam, state.channelsJson);
	//effective name jack_transport_link broadcasts (empty if unset, unlikely)
	pushStringIfChanged(mLinkAudioPeerNameParam, state.peerName);
	//receiver playout buffer (ms)
	pushFloatIfChanged(mLinkAudioLatencyMsParam, state.latencyMs);
	pushBoolIfChanged(mLinkAudioSyncToIncomingParam, state.syncToIncoming);

	auto parseJsonArray = [](const std::string& s) -> RNBO::Json {
		try {
			auto j = RNBO::Json::parse(s);
			if (j.is_array())
				return j;
		} catch (...) {}
		return RNBO::Json::array();
	};

	//The two lists are the authority: jack_transport_link publishes them key-tagged and in
	//display order. The runner never computes a slot key, it only echoes what it read.
	RNBO::Json sinks = parseJsonArray(state.sinksJson);
	RNBO::Json sources = parseJsonArray(state.sourcesJson);

	std::vector<std::string> sourceKeys;
	std::map<std::string, std::pair<std::string, std::string>> sourceIdentities; //key -> peer, channel
	for (auto& e: sources) {
		if (!e.is_object())
			continue;
		std::string key = e.value("key", std::string());
		if (key.empty())
			continue;
		sourceKeys.push_back(key);
		sourceIdentities[key] = { e.value("peer", std::string()), e.value("channel", std::string()) };
	}
	std::vector<std::string> sinkKeys;
	std::map<std::string, std::string> sinkNames;
	for (auto& e: sinks) {
		if (!e.is_object())
			continue;
		std::string key = e.value("key", std::string());
		if (key.empty())
			continue;
		sinkKeys.push_back(key);
		sinkNames[key] = e.value("name", std::string());
	}

	//jack_transport_link went away and came back, so its slot ports are new (set below, acted on
	//once the desired-state lock is released)
	bool jtlReturned = false;

	//The identity lists, in display order -- what a set stores, and what tells us whether the slot
	//list actually changed as opposed to jack_transport_link re-publishing the same one.
	{
		std::vector<std::string> sends;
		for (auto& k: sinkKeys) {
			auto it = sinkNames.find(k);
			if (it != sinkNames.end() && it->second.size())
				sends.push_back(it->second);
		}
		std::vector<std::pair<std::string, std::string>> receives;
		for (auto& k: sourceKeys) {
			auto it = sourceIdentities.find(k);
			if (it != sourceIdentities.end() && it->second.second.size())
				receives.push_back(it->second);
		}

		const bool listChanged = sends != mLinkAudioSetupLastSends ||
			receives != mLinkAudioSetupLastReceives;
		if (listChanged) {
			mLinkAudioSetupLastSends = sends;
			mLinkAudioSetupLastReceives = receives;
			mLinkAudioSetupChanged.store(true);
		}

		//Confirm the loaded set's arrangement, and notice when the user takes it over.
		std::lock_guard<std::mutex> guard(mLinkAudioDesiredMutex);

		if (!mLinkAudioEverAvailable) {
			mLinkAudioSetupChanged.store(true);
		}
		mLinkAudioEverAvailable = true;
		//What a set records, kept here rather than re-derived from the slot mirrors at save time:
		//those go empty when jack_transport_link does, and a save in that window would write the
		//emptiness down as the arrangement (see linkAudioSetup).
		mLinkAudioLastLive.sends = sends;
		mLinkAudioLastLive.receives.clear();
		for (auto& r: receives)
			mLinkAudioLastLive.receives.push_back({ r.first, r.second });

		//jack_transport_link was away and is back, so it no longer knows the arrangement we sent it
		//(and what it restored from its own config is not authoritative -- the loaded set is). Send
		//it again. Checked before the comparison below, because the two are indistinguishable by
		//list contents: a restart that came back empty looks like every slot having been deleted.
		if (mLinkAudioSawUnavailable) {
			mLinkAudioSawUnavailable = false;
			//its slot ports are new whether or not we still hold the set's arrangement, so the set's
			//edges to them need re-arming either way -- done outside the lock, below
			jtlReturned = true;
			if (mLinkAudioDesired) {
				mLinkAudioDesiredSent = false;
				mLinkAudioDesiredConverged = false;
				//another arrangement in flight, so give it its own window before its convergence
				//starts reading as a user edit
				mLinkAudioDesiredSuppressUntil = std::chrono::steady_clock::now() + linkaudio_apply_suppress_period;
			}
		}

		if (mLinkAudioDesired) {
			bool same = mLinkAudioDesired->sends == sends &&
				mLinkAudioDesired->receives.size() == receives.size();
			for (size_t i = 0; i < receives.size() && same; i++) {
				same = mLinkAudioDesired->receives[i].peer == receives[i].first &&
					mLinkAudioDesired->receives[i].channel == receives[i].second;
			}
			if (same) {
				//jack_transport_link is where we asked it to be. Hold the arrangement anyway: if jtl
				//restarts, this is what gets re-applied, in preference to whatever it restored from
				//its own config file.
				if (!mLinkAudioDesiredConverged) {
					mLinkAudioDesiredConverged = true;
					//Arriving at the loaded set's own arrangement is not a deviation from it, so it
					//must not be reported as a change -- otherwise loading a set marks it dirty,
					//depending on whether the set name has caught up by the time it's compared.
					mLinkAudioSetupChanged.store(false);
				}
			} else if (listChanged) {
				//The list moved somewhere we didn't ask for. A user edit can't be the cause -- that
				//releases the desired arrangement outright (linkAudioUserTookOver) -- so this is
				//jack_transport_link's own doing, in practice a restart that came back with a
				//different arrangement. Send it again.
				//
				//Gated on listChanged, not on the mismatch alone, so this is bounded by the number of
				//times jtl's list actually moves: an arrangement it won't accept leaves its list
				//unchanged, so we stop coming back here rather than resending on every publish.
				//
				//Deliberately not also gated on having converged once. That would be tidier -- it
				//would spare the redundant resend when jtl publishes its sink and source lists
				//separately mid-apply -- but it strands a first apply that never converged (a
				//rejected entry, or a restart we didn't observe) as permanently "in flight", with
				//nothing able to rearm it. A few idempotent resends are the cheaper mistake.
				mLinkAudioDesiredSent = false;
				mLinkAudioDesiredConverged = false;
				//in flight again, so the window that separates this load from a user edit starts over
				mLinkAudioDesiredSuppressUntil = std::chrono::steady_clock::now() + linkaudio_apply_suppress_period;
			}
		}
	}

	//outside mLinkAudioDesiredMutex: this takes mPendingConnectionsMutex, and the two are never
	//held together
	if (jtlReturned)
		rependLinkAudioSetConnections();

	reconcileLinkAudioSourceSlots(sourceKeys);
	reconcileLinkAudioSinkSlots(sinkKeys);

	auto toList = [](const std::vector<std::string>& keys) {
		std::vector<ossia::value> l;
		l.reserve(keys.size());
		for (auto& k: keys)
			l.push_back(k);
		return l;
	};
	pushListIfChanged(mLinkAudioSourcesOrderParam, toList(sourceKeys));
	pushListIfChanged(mLinkAudioSinksOrderParam, toList(sinkKeys));

	//per-source: the configured identity from the sources list, plus live telemetry joined
	//from source-status by key
	std::map<std::string, RNBO::Json> statusByKey;
	for (auto& e: parseJsonArray(state.sourceStatusJson)) {
		if (!e.is_object())
			continue;
		std::string key = e.value("key", std::string());
		if (key.size())
			statusByKey[key] = e;
	}
	for (auto& slot: mLinkAudioSourceSlots) {
		auto ident = sourceIdentities.find(slot.key);
		if (ident != sourceIdentities.end()) {
			slot.peer = ident->second.first;
			slot.channel = ident->second.second;
		}
		pushStringIfChanged(slot.peerParam, slot.peer);
		pushStringIfChanged(slot.channelParam, slot.channel);

		auto s = statusByKey.find(slot.key);
		if (s != statusByKey.end()) {
			pushFloatIfChanged(slot.buffered_ms, s->second.value("buffered_ms", 0.0));
			pushIntIfChanged(slot.dropouts, s->second.value("dropouts", 0));
			pushFloatIfChanged(slot.arrival_offset_ms, s->second.value("arrival_offset_ms", 0.0));
			pushFloatIfChanged(slot.jitter_ms, s->second.value("jitter_ms", 0.0));
			pushBoolIfChanged(slot.connected, s->second.value("connected", false));
			pushBoolIfChanged(slot.receiving, s->second.value("receiving", false));
		} else {
			pushFloatIfChanged(slot.buffered_ms, 0.0f);
			pushIntIfChanged(slot.dropouts, 0);
			pushFloatIfChanged(slot.arrival_offset_ms, 0.0f);
			pushFloatIfChanged(slot.jitter_ms, 0.0f);
			pushBoolIfChanged(slot.connected, false);
			pushBoolIfChanged(slot.receiving, false);
		}
	}

	//per-sink: name
	for (auto& slot: mLinkAudioSinkSlots) {
		auto it = sinkNames.find(slot.key);
		if (it != sinkNames.end())
			slot.nameValue = it->second;
		pushStringIfChanged(slot.name, slot.nameValue);
	}
	//Note: the graph node grouping + port labels for the jack-transport-link ports are set
	//by jack_transport_link itself (as JACK port-group/pretty-name metadata on its own
	//ports) and picked up by the standard port-property path; nothing to do here.
}

//expects to be holding the build mutex
void ProcessAudioJack::updatePorts() {
	const char ** ports = nullptr;

	char * aliases[2] = { nullptr, nullptr };
	aliases[0] = new char[jack_port_name_size()];
	aliases[1] = new char[jack_port_name_size()];

	std::vector<std::tuple<ossia::net::parameter_base *, const char *, unsigned long>> portTypes = {
		{mPortAudioSourcesParam, JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput},
		{mPortAudioSinksParam, JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput},
		{mPortMidiSourcesParam, JACK_DEFAULT_MIDI_TYPE, JackPortIsOutput},
		{mPortMidiSinksParam, JACK_DEFAULT_MIDI_TYPE, JackPortIsInput},
	};

	//get the existing children so we can decide if we need to remove some
	auto achildren = mPortAudioSourceConnectionsNode->children_names();
	std::set<std::string> curAudioSources(achildren.begin(), achildren.end());
	auto mchildren = mPortMIDISourceConnectionsNode->children_names();
	std::set<std::string> curMIDISources(mchildren.begin(), mchildren.end());

	auto aliaschildren = mPortAliases->children_names();
	std::set<std::string> removePortAliases(aliaschildren.begin(), aliaschildren.end());
	auto propchildren = mPortProps->children_names();
	std::set<std::string> removePortProps(propchildren.begin(), propchildren.end());

	{
		std::lock_guard<std::mutex> guard(mPortUUIDToNameMutex);
		mPortUUIDToName.clear();
	}

	for (auto info: portTypes) {
		auto p = std::get<0>(info);
		std::vector<ossia::value> names;

		auto portType = std::get<1>(info);
		auto portDirection = std::get<2>(info);

		if ((ports = jack_get_ports(mJackClient, NULL, portType, portDirection)) != NULL) {
			for (size_t i = 0; ports[i] != nullptr; i++) {

				jack_port_t * port = jack_port_by_name(mJackClient, ports[i]);
				if (port) {
					std::string name(ports[i]);
					names.push_back(name);
					removePortAliases.erase(name);
					removePortProps.erase(name);

					auto uuid = jack_port_uuid(port);
					if (!jack_uuid_empty(uuid)) {
						std::lock_guard<std::mutex> guard(mPortUUIDToNameMutex);
						mPortUUIDToName.insert({uuid, name});
					}

					//see if we have a connection node for this
					if (portDirection == JackPortIsOutput) {
						bool isAudio = strcmp(portType, JACK_DEFAULT_AUDIO_TYPE) == 0;
						auto parent = isAudio ? mPortAudioSourceConnectionsNode : mPortMIDISourceConnectionsNode;
						std::set<std::string>& cur = isAudio ? curAudioSources : curMIDISources;

						//if parent has it, remove from our current list
						if (parent->find_child(name) != nullptr) {
							cur.erase(name);
						} else {
							auto n = parent->create_child(name);
							auto param = n->create_parameter(ossia::val_type::LIST);

							param->add_callback([this, name, isAudio](const ossia::value& val) {
									if (isAudio) {
										mSourceAudioPortConnectionUpdates.insert(name);
									} else {
										mSourceMIDIPortConnectionUpdates.insert(name);
									}
							});

							//check out the jack connections
							mPortConnectionUpdates.insert(name);
						}
					}

					//update aliases
					auto cnt = jack_port_get_aliases(port, aliases);
					if (cnt != 0) {
						auto n = mPortAliases->find_child(name);
						if (n == nullptr) {
							n = mPortAliases->create_child(name);
							n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
							n->create_parameter(ossia::val_type::LIST);
						}

						std::vector<ossia::value> aliasValues;
						for (int i = 0; i < cnt; i++) {
							aliasValues.push_back(std::string(aliases[i]));
						}
						n->get_parameter()->push_value(aliasValues);
					} else {
						auto n = mPortAliases->remove_child(name);
					}

					updatePortProperties(port);
				}
			}
			jack_free(ports);
		}

		mPortConnectionPoll = steady_clock::now() + port_poll_timeout;

		p->push_value(names);
	}

	//remove any sources or aliases that don't exist anymore
	for (auto& n : curAudioSources) {
		mPortAudioSourceConnectionsNode->remove_child(n);
	}
	for (auto& n : curMIDISources) {
		mPortMIDISourceConnectionsNode->remove_child(n);
	}
	for (auto& n : removePortAliases) {
		mPortAliases->remove_child(n);
	}
	for (auto& n : removePortProps) {
		mPortProps->remove_child(n);
	}

	delete [] aliases[0];
	delete [] aliases[1];
}

void ProcessAudioJack::sendReset() {
	//bypass callbacks
	mSendReset.store(true);
	mSendResetParam->push_value_quiet(ossia::impulse{});
}

void ProcessAudioJack::portRenamed(jack_port_id_t id, const char * /*old_name*/, const char * /*new_name*/) {
	std::lock_guard<std::mutex> producer(mPortNotificationMutex);
	if (mMidiQueue) {
		mMidiQueue->enqueue({id, 0, JackPortChange::Rename});
		mMidiEventsPending.store(true);
	}
	if (mPortQueue) {
		mPortQueue->enqueue(std::make_pair(id, JackPortChange::Rename));
	}
}

void ProcessAudioJack::jackPortRegistration(jack_port_id_t id, int reg) {
	std::lock_guard<std::mutex> producer(mPortNotificationMutex);
	if (mMidiQueue) {
		mMidiQueue->enqueue({id, 0, reg ? JackPortChange::Register : JackPortChange::Unregister});
		mMidiEventsPending.store(true);
	}
	if (mPortQueue) {
		mPortQueue->enqueue(std::make_pair(id, reg != 0 ? JackPortChange::Register : JackPortChange::Unregister));
	}
}

void ProcessAudioJack::portConnected(jack_port_id_t a, jack_port_id_t b, bool connected) {
	std::lock_guard<std::mutex> producer(mPortNotificationMutex);
	if (mMidiQueue) {
		mMidiQueue->enqueue({a, b, JackPortChange::Connection, connected});
		mMidiEventsPending.store(true);
	}
	if (mPortQueue) {
		mPortQueue->enqueue(std::make_pair(a, JackPortChange::Connection));
		mPortQueue->enqueue(std::make_pair(b, JackPortChange::Connection));
	}
}

//XXX expects to have mutex already
bool ProcessAudioJack::createServer() {
#if JACK_SERVER
	mJackServer = jackctl_server_create(NULL, NULL);
	if (mJackServer == nullptr) {
		std::cerr << "failed to create jack server" << std::endl;
		return false;
	}
	mHasCreatedServer = true;

	//create the server, destroy on failure

	std::vector<char *> args;
	auto cleanup = [&args]() {
		for (char * a: args) {
			free(a);
		}
	};

	auto create = [this, &args]() -> bool {
		auto add_arg = [&args](std::string arg, std::string value = std::string()) {
			args.push_back(strdup(arg.c_str()));
			if (value.size()) {
				args.push_back(strdup(value.c_str()));
			}
		};

		jackctl_driver_t * audioDriver = jackctl_server_get_driver(mJackServer, jack_driver_name);
		if (audioDriver == nullptr) {
			std::cerr << "cannot get driver " << jack_driver_name << " to create jack server" << std::endl;
			return false;
		}


		add_arg("-d", jack_driver_name);

#ifndef __APPLE__
		add_arg("--device", mCardName.empty() ? "hw:0" : mCardName);
		add_arg(std::string("-X") + mMIDISystem);
		add_arg("--nperiods", std::to_string(mNumPeriods));
#endif

		add_arg("--period", std::to_string(mPeriodFrames));
		add_arg("--rate", std::to_string(mSampleRate));

		//add extra args
		if (mExtraArgs.size()) {
			std::vector<std::string> extra;

			//need to separate them out, jack seems to want args and values in the same entry in the args list like -o 2 and -i 0
			boost::algorithm::split_regex(extra, mExtraArgs, boost::regex(" -")); //space and 1 (could be 2) -, adding - back

			for (auto i = 0; i < extra.size(); i++) {
				auto e = extra[i];
				boost::algorithm::trim(e);
				if (e.size() == 0) {
					continue;
				}

				//add the - back
				if (i != 0) {
					e = "-" + e;
				}

				std::vector<std::string> v;
				boost::algorithm::split(v, e, boost::is_any_of(" "), boost::token_compress_on);

				//split arg into: option [value]
				if (v.size() == 1) {
					add_arg(v[0]);
				} else if (v.size() == 2) {
					add_arg(v[0], v[1]);
				} else {
					std::cerr << "don't know how to handle extra arg: " << e;
					return false;
				}
			}
		}

		if (jackctl_driver_params_parse(audioDriver, args.size(), const_cast<char **>(&args.front()))) {
			std::cerr << "failed to parse audio driver args ";
			for (auto a: args) {
				std::cerr << a << " ";
			}
			std::cerr << std::endl;
			return false;
		}

		//auto sigmask = jackctl_setup_signals(0);

		if (!jackctl_server_open(mJackServer, audioDriver)) {
			std::cerr << "failed to open jack server" << std::endl;
			return false;
		}

		if (jack_midi_driver_name.size()) {
			jackctl_driver_t * midiDriver = jackctl_server_get_driver(mJackServer, jack_midi_driver_name);
			if (midiDriver != nullptr && jackctl_driver_get_type(midiDriver) == JackSlave) {
				jackctl_server_add_slave(mJackServer, midiDriver);
			} else {
				std::cerr << "couldn't get jack midi driver" << std::endl;
			}
		}

		if (!jackctl_server_start(mJackServer)) {
			std::cerr << "failed to start jack server" << std::endl;
			return false;
		}

		return true;
	};

	if (!create()) {
		jackctl_server_destroy(mJackServer);
		mJackServer = nullptr;
		cleanup();
		return false;
	}
	cleanup();
	std::this_thread::sleep_for(std::chrono::seconds(2));
	return true;
#else
	return false;
#endif
}

void ProcessAudioJack::connectToMidiIf(jack_port_t* port) {
	std::lock_guard<std::mutex> guard(mMidiMutex);
	midiJackAutoConnect(mJackClient, mJackMidiIn, mResetMidiOut, port, mMidiAutoConnect,
		{config::get<bool>(config::key::ControlAutoConnectMIDI).value_or(false), true, false, false, true}, &mMidiConnections);
}

void ProcessAudioJack::handleTransportState(bool running) {
	if (running) {
		jack_transport_start(mJackClient);
	} else {
		jack_transport_stop(mJackClient);
	}
}

static void reposition(jack_client_t * client, std::function<void(jack_position_t& pos)> func) {
	jack_position_t pos;
	jack_transport_query(client, &pos);
	func(pos);
	jack_transport_reposition(client, &pos);
}

void ProcessAudioJack::handleTransportTempo(double bpm) {
	//XXX should lock? std::lock_guard<std::mutex> guard(mMutex);
	//we shouldn't actually get this callback if audio isn't active so I don't think so
	auto transportClient = mTransportClientUUID.load();
	if (jack_uuid_empty(transportClient)) {
		return;
	}

	std::string bpms = std::to_string(bpm);
	jack_set_property(mJackClient, transportClient, bpm_property_key.c_str(), bpms.c_str(), bpm_property_type);
}

void ProcessAudioJack::handleTransportBeatTime(double btime) {
	if (btime < 0.0)
		return;
	reposition(mJackClient, [btime](jack_position_t& pos) {
			//beat time is always in quater notes
			double numerator = pos.beats_per_bar;
			double denominator = pos.beat_type;
			if (denominator > 0.0) {
				const double tpb = static_cast<double>(pos.ticks_per_beat);

				/*
				double mul = denominator / 4.0;
				double bt = btime * mul;
				double bar = std::trunc(bt / numerator);
				double rem = bt - bar * numerator;
				double beat = std::trunc(rem);
				double tick = (rem - beat) * tpb;

				pos.bar = static_cast<int32_t>(bar) + 1;
				pos.beat = static_cast<int32_t>(beat) + 1;
				pos.tick = static_cast<int32_t>(std::trunc(tick));
				pos.valid = static_cast<jack_position_bits_t>(JackPositionBBT);
				*/

				//you would think that you'd set the bar/beat/tick but really you just set the frame
				//and that is the absoulte frame as if you'd be running at the same bpm from 0
				// based on code from transport.c Copyright (C) 2003 Jack O'Quin.
				double abs_tick = btime * tpb;
				double minute = abs_tick / (static_cast<double>(pos.beats_per_minute) * tpb);
				pos.frame = minute * static_cast<double>(pos.frame_rate) * 60.0;
			}
	});
}

void ProcessAudioJack::handleTransportTimeSig(double numerator, double denominator) {
	int32_t beatsPerBar = 0, beatType = 0;
	if (!validJTLTimeSig(numerator, denominator, beatsPerBar, beatType)) {
		std::cerr << "invalid time signature " << numerator << "/" << denominator << " from patcher, ignoring" << std::endl;
		return;
	}

	//jack_transport_link is the sole time-signature authority when it's present: route to it
	//instead of repositioning JACK's transport directly. The direct reposition only worked by
	//accident via a read-back jtl no longer does, and it forces a resync of Link and the MIDI clock
	//on every call.
	if (mJTLPort) {
		queueJTLTimeSig(beatsPerBar, beatType);
		return;
	}

	//no jtl endpoint known: fall back to the old direct-reposition behavior so time signature still
	//works when jack_transport_link isn't running
	reposition(mJackClient, [beatsPerBar, beatType](jack_position_t& pos) {
			pos.beats_per_bar = static_cast<float>(beatsPerBar);
			pos.beat_type = static_cast<float>(beatType);
	});
}

InstanceAudioJack::InstanceAudioJack(
		std::shared_ptr<RNBO::CoreObject> core,
		RNBO::Json conf,
		unsigned int index,
		std::string name,
		NodeBuilder builder,
		std::function<void(ProgramChange)> progChangeCallback,
		std::mutex& midiMapMutex,
		std::unordered_map<uint16_t, std::set<RNBO::ParameterIndex>>& paramMIDIMap,
		std::unordered_map<uint16_t, std::set<RNBO::MessageTag>>& inportMIDIMap
		) : mCore(core), mInstanceConf(conf), mProgramChangeCallback(progChangeCallback),
	mMIDIMapMutex(midiMapMutex), mParamMIDIMap(paramMIDIMap), mInportMIDIMap(inportMIDIMap)
{

	std::string clientName = name;
	if (conf.contains("jack") && conf["jack"].contains("client_name")) {
		clientName = conf["jack"]["client_name"];
	}

	//get jack client, fail early if we can't
	mJackClient = jack_client_open(clientName.c_str(), JackOptions::JackNoStartServer, nullptr);
	if (!mJackClient)
		throw new std::runtime_error("couldn't create jack client");

	jack_set_process_callback(mJackClient, processJackInstance, this);
	jack_set_xrun_callback(mJackClient, processJackInstanceXRun, this);

	//setup queues, these might come from different threads?
	mPortQueue = RNBO::make_unique<moodycamel::ReaderWriterQueue<std::pair<jack_port_id_t, bool>, 32>>(32);
	mPortConnectedQueue = RNBO::make_unique<moodycamel::ReaderWriterQueue<jack_port_id_t, 32>>(32);
	mProgramChangeQueue = RNBO::make_unique<moodycamel::ReaderWriterQueue<ProgramChange, 32>>(32);

	//init aliases

	RNBO::Json inletsInfo = RNBO::Json::array();
	RNBO::Json outletsInfo = RNBO::Json::array();

	if (conf.contains("inlets") && conf["inlets"].is_array()) {
		inletsInfo = conf["inlets"];
	}

	if (conf.contains("outlets") && conf["outlets"].is_array()) {
		outletsInfo = conf["outlets"];
	}

	//zero out transport position
	std::memset(&mTransportPosLast, 0, sizeof(jack_position_t));

	builder([this, &inletsInfo, &outletsInfo, index](ossia::net::node_base * root) {
		//setup jack
		auto jack = root->create_child("jack");
		auto conn = jack->create_child("connections");

		auto audio = conn->create_child("audio");
		auto midi = conn->create_child("midi");

		auto build_port_param = [this](jack_port_t * port, ossia::net::node_base * parent, const std::string& name, bool input) -> ossia::net::parameter_base * {

			//remove prefix: from string
			auto childname = name;
			auto it = childname.find(':');
			if (it != std::string::npos) {
				childname = childname.substr(it + 1);
			}

			auto n = parent->create_child(childname);

			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::BI);
			n->set(ossia::net::description_attribute{}, "Port and its connections, send port names to change, see /rnbo/jack/ports for names to connect");
			auto param = n->create_parameter(ossia::val_type::LIST);

			param->add_callback([port, input, name, this, param](const ossia::value& val) {
				std::set<std::string> add;
				std::set<std::string> remove;

				if (val.get_type() == ossia::val_type::LIST) {
					auto l = val.get<std::vector<ossia::value>>();
					std::vector<ossia::value> valid;
					bool invalidEntry = false;
					for (auto it: l) {
						if (it.get_type() == ossia::val_type::STRING) {
							add.insert(it.get<std::string>());
						} else {
							//ERROR
						}
					}

					iterate_connections(port, [&valid, &add, &remove](std::string n) {
						//we don't need to add connections that are already there
						if (add.count(n)) {
							valid.push_back(n);
							add.erase(n);
						} else {
							remove.insert(n);
						}
					});

					for (auto n: add) {
						int ret = 0;
						if (input) {
							ret = jack_connect(mJackClient, n.c_str(), name.c_str());
						} else {
							ret = jack_connect(mJackClient, name.c_str(), n.c_str());
						}
						//check response and update parameter
						if (ret == 0 || ret == EEXIST) {
							valid.push_back(n);
						} else {
							invalidEntry = true;
						}
					}
					for (auto n: remove) {
						if (input) {
							jack_disconnect(mJackClient, n.c_str(), name.c_str());
						} else {
							jack_disconnect(mJackClient, name.c_str(), n.c_str());
						}
					}
					//update param with valid entries
					if (invalidEntry) {
						//quiet to avoid recursion and deadlock
						param->set_value_quiet(valid);
					}
				}
			});

			return param;
		};

		auto audio_sinks = audio->create_child("sinks");
		auto audio_sources = audio->create_child("sources");
		auto midi_sinks = midi->create_child("sinks");
		auto midi_sources = midi->create_child("sources");

		std::string index_s = std::to_string(index);

		//client name
		{
			auto n = jack->create_child("name");
			auto p = n->create_parameter(ossia::val_type::STRING);
			std::string name(jack_get_client_name(mJackClient));

			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
			p->push_value(name);
		}

		//create i/o
		{
			std::vector<ossia::value> names;
			for (auto i = 0; i < mCore->getNumInputChannels(); i++) {
				//TODO metadata?
				auto port = jack_port_register(mJackClient,
						("in" + std::to_string(i + 1)).c_str(),
						JACK_DEFAULT_AUDIO_TYPE,
						JackPortFlags::JackPortIsInput,
						0
				);

				std::string name(jack_port_name(port));
				names.push_back(name);

				mSampleBufferPtrIn.push_back(nullptr);
				mJackAudioPortIn.push_back(port);

				mPortParamMap.insert({port, build_port_param(port, audio_sinks, name, true)});

				clear_port_properties(mJackClient, port);
				jack_uuid_t uuid = jack_port_uuid(port);
				if (!jack_uuid_empty(uuid)) {
					jack_set_property(mJackClient, uuid, RNBO_PROP_INST_ID_KEY, index_s.c_str(), rnbo_inst_id_property_type);
					//order audio ins by channel index (in1, in2, ...); midi in follows after them
					jack_set_property(mJackClient, uuid, ORDERKEY.c_str(), std::to_string(i + 1).c_str(), order_property_type);
					//pretty names from comment
					if (inletsInfo.size() > i) {
						auto info = inletsInfo[i];
						if (info.is_object() && info.contains("comment") && info["comment"].is_string()) {
							auto comment = info["comment"].get<std::string>();
							if (comment.size() > 0) {
								jack_set_property(mJackClient, uuid, JACK_METADATA_PRETTY_NAME, comment.c_str(), "text/plain");
							}
						}
					}
					//TODO meta?
				}
			}

			{
				auto n = jack->create_child("audio_ins");
				auto audio_ins = n->create_parameter(ossia::val_type::LIST);
				n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
				audio_ins->push_value(names);
			}
		}
		{
			std::vector<ossia::value> names;
			for (auto i = 0; i < mCore->getNumOutputChannels(); i++) {
				auto port = jack_port_register(mJackClient,
						("out" + std::to_string(i + 1)).c_str(),
						JACK_DEFAULT_AUDIO_TYPE,
						JackPortFlags::JackPortIsOutput,
						0
				);

				std::string name(jack_port_name(port));
				names.push_back(name);

				mSampleBufferPtrOut.push_back(nullptr);
				mJackAudioPortOut.push_back(port);

				mPortParamMap.insert({port, build_port_param(port, audio_sources, name, false)});

				clear_port_properties(mJackClient, port);
				jack_uuid_t uuid = jack_port_uuid(port);
				if (!jack_uuid_empty(uuid)) {
					jack_set_property(mJackClient, uuid, RNBO_PROP_INST_ID_KEY, index_s.c_str(), rnbo_inst_id_property_type);
					//order audio outs by channel index (out1, out2, ...); midi out follows after them
					jack_set_property(mJackClient, uuid, ORDERKEY.c_str(), std::to_string(i + 1).c_str(), order_property_type);
					//pretty names from comment
					if (outletsInfo.size() > i) {
						auto info = outletsInfo[i];
						if (info.is_object() && info.contains("comment") && info["comment"].is_string()) {
							auto comment = info["comment"].get<std::string>();
							if (comment.size() > 0) {
								jack_set_property(mJackClient, uuid, JACK_METADATA_PRETTY_NAME, comment.c_str(), "text/plain");
							}
						}
					}
					//TODO meta?
				}
			}
			{
				auto n = jack->create_child("audio_outs");
				auto audio_outs = n->create_parameter(ossia::val_type::LIST);
				n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);
				audio_outs->push_value(names);
			}
		}

		{
			mJackMidiIn = jack_port_register(mJackClient,
					"midiin1",
					JACK_DEFAULT_MIDI_TYPE,
					JackPortFlags::JackPortIsInput,
					0
			);

			//add alias so we can avoid connecting control to it
			std::string alias = std::string(jack_get_client_name(mJackClient)) + ":rnbomidiin1";
			jack_port_set_alias(mJackMidiIn, alias.c_str());

			auto n = jack->create_child("midi_ins");
			auto midi_ins = n->create_parameter(ossia::val_type::LIST);
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);

			std::string name(jack_port_name(mJackMidiIn));
			mPortParamMap.insert({mJackMidiIn, build_port_param(mJackMidiIn, midi_sinks, name, true)});

			midi_ins->push_value(ossia::value({ossia::value(name)}));

			clear_port_properties(mJackClient, mJackMidiIn);
			jack_uuid_t uuid = jack_port_uuid(mJackMidiIn);
			if (!jack_uuid_empty(uuid)) {
				jack_set_property(mJackClient, uuid, RNBO_PROP_INST_ID_KEY, index_s.c_str(), rnbo_inst_id_property_type);
				//sort after all audio ins so midi comes last
				jack_set_property(mJackClient, uuid, ORDERKEY.c_str(), std::to_string(mCore->getNumInputChannels() + 1).c_str(), order_property_type);
			}
		}
		{
			mJackMidiOut = jack_port_register(mJackClient,
					"midiout1",
					JACK_DEFAULT_MIDI_TYPE,
					JackPortFlags::JackPortIsOutput,
					0
			);
			//add alias so we can avoid connecting control to it
			std::string alias = std::string(jack_get_client_name(mJackClient)) + ":rnbomidiout1";
			jack_port_set_alias(mJackMidiOut, alias.c_str());

			auto n = jack->create_child("midi_outs");
			auto midi_outs = n->create_parameter(ossia::val_type::LIST);
			n->set(ossia::net::access_mode_attribute{}, ossia::access_mode::GET);

			std::string name(jack_port_name(mJackMidiOut));
			mPortParamMap.insert({mJackMidiOut, build_port_param(mJackMidiOut, midi_sources, name, false)});

			midi_outs->push_value(ossia::value({ossia::value(name)}));

			clear_port_properties(mJackClient, mJackMidiOut);
			jack_uuid_t uuid = jack_port_uuid(mJackMidiOut);
			if (!jack_uuid_empty(uuid)) {
				jack_set_property(mJackClient, uuid, RNBO_PROP_INST_ID_KEY, index_s.c_str(), rnbo_inst_id_property_type);
				//sort after all audio outs so midi comes last
				jack_set_property(mJackClient, uuid, ORDERKEY.c_str(), std::to_string(mCore->getNumOutputChannels() + 1).c_str(), order_property_type);
			}
		}
	});

	double sr = jack_get_sample_rate(mJackClient);
	mBufferSize = jack_get_buffer_size(mJackClient);
	mCore->prepareToProcess(sr, mBufferSize);
	mFrameMillis = 1000.0 / sr;
	mMilliFrame = sr / 1000.0;
}

InstanceAudioJack::~InstanceAudioJack() {
	if (mAudioState.load() != AudioState::Stopped) {
		stop(0.0); //stop locks
	}
	{
		std::lock_guard<std::mutex> guard(mMutex);
		if (mJackClient) {
			if (mActivated) {
				jack_deactivate(mJackClient);
				jack_set_port_registration_callback(mJackClient, nullptr, nullptr);
				jack_set_port_connect_callback(mJackClient, nullptr, nullptr);
			}
			jack_client_close(mJackClient);
			mJackClient = nullptr;
		}
		//TODO unregister ports?
	}
}

void InstanceAudioJack::addConfig(RNBO::Json& conf) {
	conf["jack"]["client_name"] = std::string(jack_get_client_name(mJackClient));
}

void InstanceAudioJack::activate() {
	std::lock_guard<std::mutex> guard(mMutex);
	//protect against double activate or deactivate
	if (!mActivated) {
		if (jack_set_port_registration_callback(mJackClient, ::jackPortRegistration, this) != 0) {
			std::cerr << "failed to jack_set_port_registration_callback" << std::endl;
		}
		if (jack_set_port_connect_callback(mJackClient, ::jackInstancePortConnection, this) != 0) {
			std::cerr << "failed to jack_set_port_connect_callback" << std::endl;
		}
		//only connects what the config indicates
		mActivated = true;
		mAudioState.store(AudioState::Idle);

		jack_activate(mJackClient);
	}
}

float computeFadeIncr(jack_client_t *client, float ms) {
	float sample_rate = static_cast<float>(jack_get_sample_rate(client));
	return 1000.0 / (sample_rate * ms);
}

void InstanceAudioJack::start(float fadems) {
	if (fadems > 0.0f) {
		mFadeIncr.store(computeFadeIncr(mJackClient, fadems));
		mFade.store(0.0f);
		mAudioState.store(AudioState::Starting);
	} else {
		mAudioState.store(AudioState::Running);
	}
}

void InstanceAudioJack::stop(float fadems) {
	std::lock_guard<std::mutex> guard(mMutex);
	if (fadems > 0.0f) {
		//fade out, if mFade is less than 1.0, it'll be quicker
		mFadeIncr.store(-computeFadeIncr(mJackClient, fadems * mFade.load()));
		mAudioState.store(AudioState::Stopping);
	} else {
		mAudioState.store(AudioState::Stopped);
	}
}

 uint16_t InstanceAudioJack::lastMIDIKey() {
	 return mLastMIDIKey.exchange(0);
 }

void InstanceAudioJack::processEvents() {
	if (!mActivated) {
		return;
	}
	//process events from audio thread and notifications

	//deactivate
	auto state = mAudioState.load();
	if (state == AudioState::Stopped) {
		mActivated = false;
		jack_deactivate(mJackClient);
		return;
	}

	//only process events while running/starting
	if (state == AudioState::Starting || state == AudioState::Running) {
		jack_port_id_t id;
		std::pair<jack_port_id_t, bool> registration;
		while (mPortQueue->try_dequeue(registration)) {
			mMidiAutoConnect.portChanged(registration.first);
			if (registration.second) connectToMidiIf(jack_port_by_id(mJackClient, registration.first));
		}
		const auto now = MidiConnections::Clock::now();
		if (now >= mMidiAutoPollNext) {
			const char** ports = jack_get_ports(mJackClient, nullptr, JACK_DEFAULT_MIDI_TYPE, 0);
			if (ports) {
				for (auto p = ports; *p; ++p) connectToMidiIf(jack_port_by_name(mJackClient, *p));
				jack_free(ports);
			}
			mMidiAutoPollNext = now + std::chrono::milliseconds(250);
		}

		//react to port connection changes
		std::set<jack_port_id_t> connections;
		while (mPortConnectedQueue->try_dequeue(id)) {
			connections.insert(id);
		}
		bool changed = false;
		for (auto id: connections) {
			auto p = jack_port_by_id(mJackClient, id);
			auto it = mPortParamMap.find(p);
			if (it != mPortParamMap.end()) {
				auto param = it->second;
				std::vector<ossia::value> names;
				iterate_connections(p, [&names](std::string name) {
						names.push_back(name);
				});
				param->push_value(names);
				changed = true;
			}
		}
		if (changed && mConfigChangeCallback != nullptr) {
			mConfigChangeCallback();
		}

		ProgramChange c;
		while (mProgramChangeQueue->try_dequeue(c)) {
			mProgramChangeCallback(c);
		}
	}
}

void InstanceAudioJack::xrun() {
	mXRunCount.fetch_add(1, std::memory_order_relaxed);
}

//main thread only
std::chrono::nanoseconds InstanceAudioJack::spareProcessTime() {
	//the share of the period's unused time we let non-DSP work take
	const double headroomShare = 0.1;
	//how long to stay at zero after an xrun
	const auto xrunBackoff = std::chrono::seconds(2);

	const auto zero = std::chrono::nanoseconds::zero();
	if (!mActivated) {
		return zero;
	}

	const auto now = steady_clock::now();
	const auto xruns = mXRunCount.load(std::memory_order_relaxed);
	if (xruns != mXRunCountLast) {
		mXRunCountLast = xruns;
		mSpareBackoffUntil = now + xrunBackoff;
	}
	if (now < mSpareBackoffUntil) {
		return zero;
	}

	//jack_cpu_load is a smoothed percentage for the whole graph, so it lags: the xrun backoff
	//above is what reacts to a spike
	const double load = std::clamp(static_cast<double>(jack_cpu_load(mJackClient)) / 100.0, 0.0, 1.0);
	const double periodNanos = static_cast<double>(mBufferSize) * mFrameMillis * 1.0e6;
	return std::chrono::nanoseconds(static_cast<std::chrono::nanoseconds::rep>(periodNanos * (1.0 - load) * headroomShare));
}

void InstanceAudioJack::stopAutoConnect() {
	std::lock_guard<std::mutex> guard(mPortMutex);
	mConnect = false;
}

void InstanceAudioJack::connect() {
	mConnect = true;

	RNBO::Json outlets;
	if (mInstanceConf.contains("outlets") && mInstanceConf["outlets"].is_array()) {
		outlets = mInstanceConf["outlets"];
	}
	RNBO::Json inlets;
	if (mInstanceConf.contains("inlets") && mInstanceConf["inlets"].is_array()) {
		inlets = mInstanceConf["inlets"];
	}

	bool autoConnect = false;
	bool indexed = false;
	bool portgroup = config::get<bool>(config::key::InstanceAutoConnectPortGroup).value_or(false);
	{
		auto v = config::get<bool>(config::key::InstanceAutoConnectAudio);
		if (v) {
			autoConnect = *v;
		}
		v = config::get<bool>(config::key::InstanceAutoConnectAudioIndexed);
		if (v) {
			indexed = *v;
		}
	}


	//if we use port group for identifying connections, we don't care if it is physical
	const unsigned long portflags = portgroup ? 0 : JackPortIsPhysical;

	if (autoConnect || indexed || portgroup) {
		auto remap = [indexed](RNBO::Json ioletConf, size_t i) -> int {
			int index = static_cast<int>(i);
			if (indexed && ioletConf.is_array()) {
				if (ioletConf.size() <= i) {
					std::cerr << "iolet index << " << i << " out of range" << std::endl;
					return -1;
				}
				auto cur = ioletConf[i];
				if (!(cur.is_object() && cur.contains("index"))) {
					std::cerr << "iolet index << " << i << " data invalid" << std::endl;
					return -1;
				}
				index = cur["index"].get<int>() - 1;
			}
			return index;
		};

		//connect hardware/port group audio outputs to our inputs
		{
			auto ports = port_names(jack_get_ports(mJackClient, NULL, JACK_DEFAULT_AUDIO_TYPE, portflags|JackPortIsOutput), portgroup);
			for (size_t i = 0; i < mJackAudioPortIn.size(); i++) {
				int index = remap(inlets, i);
				if (index >= 0 && index < ports.size()) {
					jack_connect(mJackClient, ports[static_cast<size_t>(index)].c_str(), jack_port_name(mJackAudioPortIn.at(i)));
				}
			}
		}

		//connect hardware/port group audio inputs to our outputs
		{
			auto ports = port_names(jack_get_ports(mJackClient, NULL, JACK_DEFAULT_AUDIO_TYPE, portflags|JackPortIsInput), portgroup);
			for (size_t i = 0; i < mJackAudioPortOut.size(); i++) {
				int index = remap(outlets, i);
				if (index >= 0 && index < ports.size()) {
					jack_connect(mJackClient, jack_port_name(mJackAudioPortOut.at(i)), ports[static_cast<size_t>(index)].c_str());
				}
			}
		}
	}

	{
		auto ports = port_names(jack_get_ports(mJackClient, NULL, JACK_DEFAULT_MIDI_TYPE, portflags), portgroup);
		for (auto port: ports) {
			connectToMidiIf(jack_port_by_name(mJackClient, port.c_str()));
		}
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

void InstanceAudioJack::connectToMidiIf(jack_port_t* port) {
	if (!port) return;
	bool portgroup = config::get<bool>(config::key::InstanceAutoConnectPortGroup).value_or(false);
	if (portgroup) {
		std::lock_guard<std::mutex> guard(mRNBOGraphPortGroupNamesMutex);
		portgroup = mRNBOGraphPortGroupNames.count(jack_port_name(port)) != 0;
	}
	std::lock_guard<std::mutex> guard(mPortMutex);
	midiJackAutoConnect(mJackClient, mJackMidiIn, mJackMidiOut, port, mMidiAutoConnect,
		{mConnect, config::get<bool>(config::key::InstanceAutoConnectMIDI).value_or(false),
		 config::get<bool>(config::key::InstanceAutoConnectMIDIHardware).value_or(false), portgroup, false});
}

void InstanceAudioJack::process(jack_nframes_t nframes) {
	auto midiOutBuf = jack_port_get_buffer(mJackMidiOut, nframes);
	jack_midi_clear_buffer(midiOutBuf);

	//get the buffers
	for (auto i = 0; i < mSampleBufferPtrIn.size(); i++)
		mSampleBufferPtrIn[i] = reinterpret_cast<jack_default_audio_sample_t *>(jack_port_get_buffer(mJackAudioPortIn[i], nframes));
	for (auto i = 0; i < mSampleBufferPtrOut.size(); i++)
		mSampleBufferPtrOut[i] = reinterpret_cast<jack_default_audio_sample_t *>(jack_port_get_buffer(mJackAudioPortOut[i], nframes));

	const auto state = mAudioState.load();
	if (state == AudioState::Idle || state == AudioState::Stopped) {
		for (auto i = 0; i < mSampleBufferPtrOut.size(); i++) {
			memset(mSampleBufferPtrOut[i], 0, sizeof(jack_default_audio_sample_t) * nframes);
		}
	} else {
		//get the current time
		auto nowms = mCore->getCurrentTime();

		//TODO sync to jack's time?

		//query the jack transport
		if (sync_transport.load()) {
			jack_position_t jackPos;
			auto state = jack_transport_query(mJackClient, &jackPos);

			//only use JackTransportRolling and JackTransportStopped
			bool rolling = state == jack_transport_state_t::JackTransportRolling;
			if (state != mTransportStateLast && (rolling || state == jack_transport_state_t::JackTransportStopped)) {
				RNBO::TransportEvent event(nowms, rolling ? RNBO::TransportState::RUNNING : RNBO::TransportState::STOPPED);
				mCore->scheduleEvent(event);
			}
			//if bbt is valid, check details
			if (jackPos.valid & JackPositionBBT) {
				auto lastValid = mTransportPosLast.valid & JackPositionBBT;

				//TODO check bbt_offset valid and compute

				//tempo
				if (!lastValid || mTransportPosLast.beats_per_minute != jackPos.beats_per_minute) {
					mCore->scheduleEvent(RNBO::TempoEvent(nowms, jackPos.beats_per_minute));
				}

				//time sig
				if (!lastValid || mTransportPosLast.beats_per_bar != jackPos.beats_per_bar || mTransportPosLast.beat_type != jackPos.beat_type) {
					mCore->scheduleEvent(RNBO::TimeSignatureEvent(nowms, static_cast<int>(std::ceil(jackPos.beats_per_bar)), static_cast<int>(std::ceil(jackPos.beat_type))));
				}

				//beat time
				if (!lastValid || mTransportPosLast.beat != jackPos.beat || mTransportPosLast.bar != jackPos.bar || mTransportPosLast.tick != jackPos.tick) {
					if (jackPos.ticks_per_beat > 0.0 && jackPos.beat_type > 0.0) { //should always be true, but just in case
																																				 //beat and bar start a 1
						double beatTime = static_cast<double>(jackPos.beat - 1) * 4.0 / jackPos.beat_type;
						beatTime +=  static_cast<double>(jackPos.bar - 1)  * jackPos.beats_per_bar * 4.0 / jackPos.beat_type;
						//the tick fraction is a fraction of a beat_type note, so it needs the same
						//4/beat_type factor as the beat and bar terms above to become quarter-note beat
						//time. Without it, 6/8 advanced beat time at twice the right rate inside each
						//beat and then jumped backwards at the beat boundary.
						beatTime += static_cast<double>(jackPos.tick) / jackPos.ticks_per_beat * 4.0 / jackPos.beat_type;
						mCore->scheduleEvent(RNBO::BeatTimeEvent(nowms, beatTime));
					}
				}
			}

			mTransportPosLast = jackPos;
			mTransportStateLast = state;
		}

		//get midi in
		{
			mMIDIInList.clear();
			auto midi_buf = jack_port_get_buffer(mJackMidiIn, nframes);
			jack_nframes_t count = jack_midi_get_event_count(midi_buf);
			jack_midi_event_t evt;


			//try lock, might not succeed, won't block
			std::unique_lock<std::mutex> guard(mMIDIMapMutex, std::try_to_lock);

			uint16_t lastKey = 0;

			int8_t acceptchan = mMIDIInputChannel;
			for (auto i = 0; i < count; i++) {
				jack_midi_event_get(&evt, midi_buf, i);

				//time is in frames since the first frame in this callback
				RNBO::MillisecondTime off = (RNBO::MillisecondTime)evt.time * mFrameMillis;
				auto time = nowms + off;

				if (evt.size <= 3) {
					std::array<uint8_t, 3> bytes = { 0, 0, 0 };

					std::memcpy(bytes.data(), evt.buffer, std::min(bytes.size(), evt.size));
					auto key = midimap::key(bytes[0], bytes[1]);

					if (key != 0) {
						lastKey = key;

						if (guard.owns_lock()) {
							bool mapped = false;
							{
								//eval midi map if we have the lock
								auto it = mParamMIDIMap.find(key);
								if (it != mParamMIDIMap.end()) {
									double value = midimap::value(bytes[0], bytes[1], bytes[2]);
									for (auto paramId: it->second) {
										mCore->setParameterValueNormalized(paramId, value, time);
									}
									mapped = true;
								}
							}
							{
								//eval midi map if we have the lock
								auto it = mInportMIDIMap.find(key);
								if (it != mInportMIDIMap.end()) {
									double value = midimap::value(bytes[0], bytes[1], bytes[2], false); //un-normalized value
									for (auto tag: it->second) {
										mCore->sendMessage(tag, static_cast<RNBO::number>(value));
									}
									mapped = true;
								}
							}

							if (mapped) {
								continue;
							}
						}
					}

					//if we're filtering midi and the byte has status
					uint8_t status = bytes[0] & 0xF0;
					if (acceptchan >= 0 && (status & 0x80) != 0) {
						switch (status) {
							case midimap::NOTE_ON:
							case midimap::NOTE_OFF:
							case midimap::CONTROL_CHANGE:
							case midimap::KEY_PRESSURE:
							case midimap::CHANNEL_PRESSURE:
							case midimap::PITCH_BEND_CHANGE:
							case midimap::PROGRAM_CHANGE: {
								int8_t chan = static_cast<int8_t>(bytes[0] & 0x0F);
								if (chan != acceptchan) {
									continue;
								}
							}
								break;
							default:
								break;
						};
					}

					//look for program change to change preset
					if (mProgramChangeQueue && evt.size == 2 && (evt.buffer[0] & 0xF0) == 0xC0) {
						mProgramChangeQueue->enqueue(ProgramChange { .chan = static_cast<uint8_t>(evt.buffer[0] & 0x0F), .prog = static_cast<uint8_t>(evt.buffer[1]) });
					}
				}

				for (size_t offset = 0; offset < evt.size; offset += 3) {
					mMIDIInList.addEvent(RNBO::MidiEvent(time, 0, evt.buffer + offset, std::min((size_t)3, evt.size - offset)));
				}
			}

			//report last key
			if (lastKey) {
				mLastMIDIKey.store(lastKey);
			}
		}

		//RNBO process
		mCore->process(
				static_cast<jack_default_audio_sample_t **>(mSampleBufferPtrIn.size() == 0 ? nullptr : &mSampleBufferPtrIn.front()), mSampleBufferPtrIn.size(),
				static_cast<jack_default_audio_sample_t **>(mSampleBufferPtrOut.size() == 0 ? nullptr : &mSampleBufferPtrOut.front()), mSampleBufferPtrOut.size(),
				nframes, &mMIDIInList, &mMIDIOutList);

		//process midi out
		if (mMIDIOutList.size()) {
			//TODO do we need to sort the list??
			jack_nframes_t last = 0; //assure that we always got up
			for (const auto& e : mMIDIOutList) {
				auto t = e.getTime();
				jack_nframes_t frame = static_cast<jack_nframes_t>(std::max(0.0, t - nowms) * mMilliFrame);
				last = frame = std::max(last, frame);
				jack_midi_event_write(midiOutBuf, frame, e.getData(), e.getLength());
			}
			mMIDIOutList.clear();
		}

		if (state != AudioState::Running) {
			float fade = mFade.load();
			float incr = mFadeIncr.load();
			for (auto i = 0; i < nframes; i++) {
				float mul = std::clamp(fade, 0.0f, 1.0f);
				for (auto it: mSampleBufferPtrOut) {
					it[i] *= mul;
				}
				fade += incr;
				if (fade >= 1.0f)
					break;
			}
			mFade.store(std::clamp(fade, 0.0f, 1.0f));
			if (fade >= 1.0f || fade <= 0.0) {
				if (state == AudioState::Starting) {
					mAudioState.store(AudioState::Running);
				} else {
					mAudioState.store(AudioState::Stopped);
				}
			}
		}
	}
}

void InstanceAudioJack::jackPortRegistration(jack_port_id_t id, int reg) {
	std::lock_guard<std::mutex> producer(mPortNotificationMutex);
	// Track both ends of the port lifetime for auto-connect candidate state.
	if (mPortQueue) {
		mPortQueue->enqueue(std::make_pair(id, reg != 0));
	}
}

void InstanceAudioJack::portConnected(jack_port_id_t a, jack_port_id_t b, bool /*connected*/) {
	std::lock_guard<std::mutex> producer(mPortNotificationMutex);
	mPortConnectedQueue->enqueue(a);
	mPortConnectedQueue->enqueue(b);
}
