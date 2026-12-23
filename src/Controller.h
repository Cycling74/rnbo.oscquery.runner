#pragma once

#include <vector>
#include <mutex>
#include <thread>
#include <atomic>
#include <optional>
#include <set>
#include <memory>
#include <functional>
#include <unordered_map>

#include <boost/filesystem.hpp>
#include <boost/optional.hpp>

#include "Instance.h"
#include "ProcessAudio.h"
#include "Queue.h"
#include "DB.h"
#include "SetDirtyState.h"

//forward declarations
namespace runner { class ListenerProtocol; }
namespace ossia {
	namespace net {
		class multiplex_protocol;
		class network_context;
	}
}

struct PackageInstallOptions {
	bool force = false; //ignore package collisions, write everything
	//names
	std::set<std::string> skip_patchers;
	std::set<std::string> skip_sets;
};

#ifdef RNBO_USE_DBUS
class RnboUpdateServiceProxy;
#endif

//An object which controls the whole show
class Controller {
	public:
		using PendingPresetMap = std::unordered_map<unsigned int, RNBO::Json>;
		Controller(std::string server_name = "rnbo");
		~Controller();

		bool replaceDB(boost::filesystem::path& path);

		//return null on failure
		std::shared_ptr<Instance> loadLibrary(const std::string& path, std::string cmdId = std::string(), RNBO::Json conf = nullptr, bool saveConfig = true, unsigned int instanceIndex = 0, const boost::filesystem::path& config_path = boost::filesystem::path(), bool refreshPorts = true);
		//load set marked as initial, or.. if that doesn't exist, load lastSetName
		void loadInitialSet();
		void loadSet(std::string name);
#ifdef RNBO_OSCQUERY_BUILTIN_PATCHER
		bool loadBuiltIn();
#endif

		//returns true until we should quit
		bool processEvents();

		bool tryActivateAudio(bool startServer = true);

	private:

		//for calling back from mapped params and ports
		void dispatchOSC(const std::string& addr, const ossia::value& value);
		//Entry point for OSC that resolved to no node in our tree. Connected to the device's
		//on_unhandled_message, so it only ever sees traffic that actually arrived over the
		//network -- which is what makes it the right and only place to accept jack_transport_link's
		//Link Audio state push.
		void onUnhandledOSC(const std::string& addr, const ossia::value& val);
		//Forward a /jacklink/state/... push to the audio implementation. Split out of
		//onUnhandledOSC rather than reached from it unconditionally, so that dispatchOSC's
		//outbound path cannot feed our own values back in as if jack_transport_link had sent them.
		void handleLinkTransportOSC(const std::string& addr, const ossia::value& val);
		//Push a value into every local parameter mapped to this OSC address. Reached both from
		//inbound network traffic and from dispatchOSC, which is why it isn't the slot itself.
		void dispatchOSCMapped(const std::string& addr, const ossia::value& val);

		void registerOSCMapping(bool doregister, const std::string& oscaddr, const std::string& localaddr);

		//for OSC listeners (params and inports)
		//OSC addr -> local addresss eg [/rnbo/inst/0/params/foo/normalized]
		std::recursive_mutex mOSCMapMutex;
		std::unordered_map<std::string, std::set<std::string>> mOSCToParam;
		//for messages that call back from parameter updates into other parameter updates
		Queue<std::pair<std::string, ossia::value>> mOSCMappedUpdateQueue;

		void doLoadSet(SetInfo& setInfo, boost::optional<PendingPresetMap>& preset, bool restore = false);
		void restoreSet(SetInfo info);

		void reportActive();
		void clearInstances(std::lock_guard<std::mutex>&, float fadeTime);
		void unloadInstance(std::lock_guard<std::mutex>&, unsigned int index);

		void registerCommands();
		void processCommands();
		void reportCommandResult(std::string id, RNBO::Json res);
		void reportCommandError(std::string id, unsigned int code, std::string message);
		void reportCommandStatus(std::string id, RNBO::Json obj, bool printerr = false);

		void handleActive(bool active);
		void updateDiskStats();
		void updateDatafileStats();
		void updateListenersList();
		void restoreListeners();
		void installListener(const DB::Listener& listener, bool persist);

		std::unordered_map<std::string, std::function<void(const std::string& method, const std::string& id, const RNBO::Json& params)>> mCommandHandlers;

		SetInfo setInfo(bool withPending = false);
		void resetSetDirtyBaseline(const SetInfo* saved = nullptr, bool loading = false);
		void updateSetDirty();
		void watchSetInstance(const std::shared_ptr<Instance>& instance);
		RNBO::Json setDeviceState(const std::shared_ptr<Instance>& instance, const boost::filesystem::path& library);
		SetDirtyState mSetDirtyState;
		std::atomic<bool> mSetMetaChanged { false };
		bool mSetInstancesChanged = false;
		bool mSetConnectionsChanged = false;
		bool mSetLinkChanged = false;
		bool mSetDirtyPublished = false;
#ifdef RNBO_LOG_SET_DIRTY
		std::string mSetDirtyLogged;
#endif
		bool mSetLinkBaselineKnown = false;
		std::set<unsigned int> mSetDeviceChecks;
		std::set<unsigned int> mSetTrackedDevices;

		void patcherStore(
				const std::string& name,
				const boost::filesystem::path& libFile,
				const boost::filesystem::path& configFilePath,
				const boost::filesystem::path& rnboPatchPath,
				const std::string& maxRNBOVersion,
				const RNBO::Json& config,
				bool migratePresets,
				std::string uuid = std::string(),
				std::string runner_rnbo_version = std::string()
		);

		//queue a saveSet, this is thread safe, saveLast will happen in the process() thread
		void queueSave();

		void updatePatchersInfo(std::string addedOrUpdated = std::string());
		void destroyPatcher(const std::string& name);

		//only to be called during setup or in the command thread
		void updateSetNames();
		void updateSetInitialName(std::string name);
		void updateSetViews(const std::string& setname);
		//need to lock build mutex around these
		void addSetView(std::string setname, int index);
		void removeSetView(int index);
		void reportSetViewOrder(const std::string& setname);

		void updateSetPresetNames();
		//returns name, preset_index
		std::tuple<std::string, int> saveSetPreset(const std::string& setName, std::string presetName, int index = -1);
		void loadSetPreset(const std::string& setName, std::string presetName);
		void handleInstancePresetLoad(unsigned int index, const std::string& setName, const std::string& presetName);
		void handleInstancePresetSave(unsigned int index, const std::string& setName, const std::string& presetName);

		unsigned int nextInstanceIndex();

		//returns the backup name
		std::string installPackage(const boost::filesystem::path& location, PackageInstallOptions options = {});

		//guard by mInstanceMutex
		std::string mPendingSetPresetName;
		std::set<unsigned int> mInstancesPendingPresetLoad;

		void handleProgramChange(ProgramChange);
		void ensureSet(std::string& name);
		std::string getCurrentSetName();
		std::string getCurrentSetPresetName();

		std::shared_ptr<DB> mDB;
		std::unique_ptr<ossia::net::generic_device> mServer;
		std::shared_ptr<ossia::net::network_context> mOssiaContext;
		ossia::net::multiplex_protocol * mProtocol;
		std::mutex mOssiaContextMutex;

		ossia::net::node_base * mInstancesNode;
		ossia::net::parameter_base * mResponseParam = nullptr;
		ossia::net::node_base * mInstanceLoadNode;
		ossia::net::node_base * mPatchersNode;
		ossia::net::node_base * mSetsNode;

		ossia::net::node_base * mSetLoadNode = nullptr;
		ossia::net::node_base * mSetPresetLoadNode = nullptr;
		ossia::net::parameter_base * mSetPresetLoadedParam = nullptr;
		ossia::net::parameter_base * mSetPresetLoadedIndexParam = nullptr;
		ossia::net::parameter_base * mSetPresetCountParam = nullptr;
		ossia::net::parameter_base * mSetPresetIndexesParam = nullptr;
		ossia::net::parameter_base * mSetPresetEntriesParam = nullptr;

		ossia::net::parameter_base * mSetCurrentNameParam = nullptr;
		ossia::net::parameter_base * mSetInitialNameParam = nullptr;

		ossia::net::parameter_base * mSetMetaParam = nullptr;

		ossia::net::node_base * mSetViewsListNode = nullptr;
		ossia::net::parameter_base * mSetViewsOrderParam = nullptr;

		std::mutex mSetNamesMutex;
		bool mSetNamesUpdated = false;
		std::vector<ossia::value> mSetNames;
		std::unordered_map<std::string, std::string> mSetUUIDs;

		std::mutex mSetPresetNamesMutex;
		bool mSetPresetNamesUpdated = false;
		std::vector<ossia::value> mSetPresetNameValues;
		std::set<std::string> mSetPresetNames;
		bool mSetPresetSaved = false; //async from instances

		std::mutex mSetLoadPendingMutex;
		boost::optional<SetInfo> mSetLoadPending;
		boost::optional<PendingPresetMap> mSetLoadPendingPreset; //json to load after loading set, used for set reload
		bool mSetLoadPendingRestore = false; //the pending set is the graph as it was before audio stopped
		boost::optional<SetInfo> mAudioRestartSet; //the graph when audio was last stopped

		ossia::net::parameter_base * mSetDirtyParam = nullptr;

		//instance, path to SO, path to config
		std::vector<std::tuple<std::shared_ptr<Instance>, boost::filesystem::path, boost::filesystem::path>> mInstances;

		std::vector<std::shared_ptr<Instance>> mStoppingInstances;
		bool mResetPending = false;

		ossia::net::parameter_base * mDiskSpaceParam = nullptr;
		ossia::net::parameter_base * mDataFileDirMTimeParam = nullptr;
		std::uintmax_t mDiskSpaceLast = 0;
		std::string mDataFileDirMTimeLast;

		ossia::net::parameter_base * mMigrationAvailable = nullptr;

		std::chrono::duration<int> mDiskSpacePollPeriod = std::chrono::seconds(10);
		std::chrono::time_point<std::chrono::steady_clock> mDiskSpacePollNext;

		std::chrono::duration<int> mDatafilePollPeriod = std::chrono::seconds(1);
		std::chrono::time_point<std::chrono::steady_clock> mDatafilePollNext;

		std::shared_ptr<ProcessAudio> mProcessAudio;
		ossia::net::parameter_base * mAudioActive;
		std::mutex mBuildMutex;
		std::mutex mInstanceMutex;

		//for saving/restoring while toggling audio settings
		std::unordered_map<unsigned int, RNBO::UniquePresetPtr> mInstanceLastPreset;

		Queue<std::string> mCommandQueue;

		std::mutex mSaveMutex;
		bool mSave = false;
		//a timeout for when to save, debouncing
		boost::optional<std::chrono::time_point<std::chrono::steady_clock>> mSaveNext;

		boost::optional<std::chrono::time_point<std::chrono::steady_clock>> mProcessNext;

		ossia::net::parameter_base * mListenersListParam = nullptr;
		std::chrono::steady_clock::time_point mNextListenerErrorCheck{};
		std::unordered_map<std::string, runner::ListenerProtocol*> mListenerProtocol; // owned by mProtocol

		float mInstFadeInMs = 20.0f;
		float mInstFadeOutMs = 20.0f;

		int mPatcherProgramChangeChannel = 17; //0 == omni, 17 == none
		int mSetProgramChangeChannel = 17; //0 == omni, 17 == none
		int mSetPresetProgramChangeChannel = 17; //0 == omni, 17 == none

		boost::filesystem::path mSourceCache;
		boost::filesystem::path mCompileCache;

		bool mFirstSetLoad = true;

    std::string mSystemPrettyName;

		ossia::net::node_base * mUpdateNode = nullptr;
		ossia::net::parameter_base * mUpdateSupportedParam = nullptr;
#ifdef RNBO_USE_DBUS
		std::shared_ptr<RnboUpdateServiceProxy> mUpdateServiceProxy;
		ossia::net::parameter_base * mLatestRunnerVersion = nullptr;
		bool setupUpdateService();

		std::chrono::duration<int> mUpdateServicePollPeriod = std::chrono::seconds(10);
		std::chrono::time_point<std::chrono::steady_clock> mUpdateServicePollNext;
#endif
};
