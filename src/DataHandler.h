#pragma once

#include <RNBO.h>
#include "Queue.h"

#include <ossia/network/generic/generic_parameter.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <functional>
#include <set>
#include <unordered_map>

#include <readerwriterqueue/readerwriterqueue.h>
#include <concurrentqueue/concurrentqueue.h>

#include <boost/filesystem.hpp>
#include <boost/optional.hpp>
#include <boost/none.hpp>

using DataCaptureCallback = std::function<void(std::string datarefId, RNBO::DataType datatype, std::vector<char>&& data)>;

struct DataCaptureData;
class MapData;
class DataRefInfo;
class DataTypeInfo;
class DataLoadJobQueue;

//setup to serialize data out of RNBO to a file
class RunnerExternalDataHandler : public RNBO::ExternalDataHandler, public std::enable_shared_from_this<RunnerExternalDataHandler> {
	public:
		RunnerExternalDataHandler(const std::vector<std::string>& datarefIds, const RNBO::Json& datarefDesc);
		~RunnerExternalDataHandler();

		virtual void processBeginCallback(RNBO::DataRefIndex numRefs, RNBO::ConstRefList refList, RNBO::UpdateRefCallback updateDataRef, RNBO::ReleaseRefCallback releaseDataRef) override;
		virtual void processEndCallback(RNBO::DataRefIndex numRefs, RNBO::ConstRefList refList) override;

		RNBO::Json fileMappingJson();

		void requestLoad(const std::string& datarefId, const std::string& fileName);

		void load(const std::string& datarefId, const boost::filesystem::path& filePath);

		void handleMeta(const std::string& datarefId, const RNBO::Json& meta);

		void capture(std::string datarefId, DataCaptureCallback callback);
		//how long each process callback may spend copying data out for a capture, set from the main thread.
		//a callback always copies at least one block, so a capture makes progress even at zero.
		void captureBudget(std::chrono::nanoseconds perCallback) { mCaptureBudgetNanos.store(perCallback.count(), std::memory_order_relaxed); }

		void processEvents(std::unordered_map<std::string, ossia::net::parameter_base *>& dataRefNodes);

		void handleSharedMappingChange(const std::string& key, std::shared_ptr<MapData> ptr);
	private:
		std::shared_ptr<DataLoadJobQueue> mDataLoader;

		bool mHasRunProcess = false; //bug workaround
		RNBO::Index get_index(const std::string& datarefId) const;
		std::shared_ptr<MapData> make_map(const std::string& datarefId, boost::optional<RNBO::Index> index = boost::none) const;

		std::mutex mMutex;
		std::atomic<std::chrono::nanoseconds::rep> mCaptureBudgetNanos = 0;

		//audio thread only: the capture being worked on. It stays here across process callbacks until
		//it has something for the main thread, and until the response queue has taken it.
		std::shared_ptr<DataCaptureData> mProcessCapture;
		bool mProcessCaptureReturn = false;
		bool captureStep(DataCaptureData& req, RNBO::DataRefIndex numRefs, RNBO::ConstRefList refList);

		std::vector<std::shared_ptr<MapData>> mProcessMappings;
		std::vector<std::weak_ptr<MapData>> mMappings;
		std::vector<DataTypeInfo> mDataTypeDataBytes;

		std::unordered_map<std::string, RNBO::Index> mIndexLookup;

		moodycamel::ConcurrentQueue<std::shared_ptr<DataCaptureData>> mDataRequest; // into process
		moodycamel::ReaderWriterQueue<std::shared_ptr<DataCaptureData>> mDataResponse; // from process

		moodycamel::ReaderWriterQueue<std::shared_ptr<MapData>> mMapRequest; // into process from processEvents
		moodycamel::ReaderWriterQueue<std::shared_ptr<MapData>> mMapResponse; // from process

		//get info from the process side
		moodycamel::ReaderWriterQueue<std::shared_ptr<DataRefInfo>> mInfoRequest; // into process from processEvents
	 	moodycamel::ReaderWriterQueue<std::shared_ptr<DataRefInfo>> mInfoResponse; // from process

		Queue<std::pair<std::string, std::shared_ptr<MapData>>> mSharedRefChanged; //from various threads into processEvents
		Queue<std::shared_ptr<MapData>> mDataLoad; //from data loading threads into processEvents

		std::unordered_map<std::string, std::set<std::string>> mObservers; //shared key -> datarefId
		std::unordered_map<std::string, std::string> mShared; //datarefId -> shared key

		//index -> key
		std::unordered_map<RNBO::Index, std::string> mObserving;
		std::unordered_map<RNBO::Index, std::string> mSharing;
		std::set<RNBO::Index> mSystem;

		//map of dataref name to file name
		std::unordered_map<std::string, std::string> mDataRefFileNameMap;
};
