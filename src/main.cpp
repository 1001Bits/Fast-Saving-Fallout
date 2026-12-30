#include "PCH.h"
#include "Plugin.h"
#include "Settings.h"
#include "SaveIOAccelerator.h"
#include "F4SESerializationHook.h"
#include "AsyncVMSerializer.h"
#include "StringTableCache.h"
#include "SaveCompression.h"
#include "FormIDMapLock.h"

// ── Fallout 4 Multi-Runtime Plugin ──────────────────────────────────────────
// Fast Saving Fallout — SLACK + Seamless Saving combined for Fallout 4
//
// Layers:
//   1. F4SE API-level hooks: intercept WriteRecordData/OpenRecord in F4SE.dll
//      (buffers cosave data at the source, before it becomes file I/O)
//   2. Win32 I/O hooks: intercept WriteFile/ReadFile/CreateFile/CloseHandle
//      (buffers .fos.tmp save writes and .fos load reads)
//   3. Async VM serializer: bg-thread Papyrus serialization (Seamless port)
//   4. FormID race lock: spinlock around BGSSaveLoadFormIDMap::AddFormID

using namespace std;
using namespace F4SE::stl;
using namespace REL;

constexpr size_t TRAMPOLINE_SIZE = 1u << 11;

const auto RUNTIME_VERSION_MIN = Relocate(
	F4SE::RUNTIME_1_10_163,
	F4SE::RUNTIME_1_10_984,
	F4SE::RUNTIME_VR_1_2_72
);
const auto RUNTIME_VERSION_MAX = REL::Version{ 9, 9, 9 };

// ── Lifecycle ────────────────────────────────────────────────────────────────

inline void OnModuleLoad()
{
	// Layer 1: F4SE API-level serialization hooks
	FastSave::F4SESerializationHook::Install();

	// Layer 2: Win32 I/O hooks (WriteFile, ReadFile, etc.)
	FastSave::SaveIOAccelerator::GetSingleton().Install();

	// Layer 3: Async VM serializer (Seamless Saving FO4 port — bg thread VM save)
	FastSave::AsyncVMSerializer::Install();

	// Layer 4: BSScript string-table cache (Seamless port — dedupe BSFixedString
	// writes across saves; replaces engine's per-call CRC32 + hashmap probe).
	FastSave::StringTableCache::Install();

	// Layer 5: per-form save compression codec swap — libdeflate replaces the
	// engine's zlib deflate (same zlib container format, saves stay vanilla-
	// loadable; 3-6× faster and no 268KB scrap churn per form).
	FastSave::SaveCompression::Install();

	// Safety: spinlock around BGSSaveLoadFormIDMap::AddFormID so bg-thread VM
	// save can't race the main-thread form save on the global formID hashmap.
	FastSave::FormIDMapLock::Install();

	logger::info("All hooks installed");
}

// ── F4SE Entry Points ────────────────────────────────────────────────────────

namespace
{
	void OpenLog()
	{
	#ifndef NDEBUG
		auto sink = make_shared<spdlog::sinks::msvc_sink_mt>();
	#else
		auto path = logger::log_directory();
		if (!path) {
			report_and_fail("Failed to find standard logging directory.");
		}
		const auto gamepath = Module::IsVR() ? "Fallout4VR/F4SE" : "Fallout4/F4SE";
		if (!path.value().generic_string().ends_with(gamepath)) {
			path = path.value().parent_path().append(gamepath);
		}
		*path /= fmt::format("{}.log", Plugin::NAME);
		auto sink = make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
	#endif

		const auto level = spdlog::level::trace;
		auto log = make_shared<spdlog::logger>("global log", move(sink));
		log->set_level(level);
		log->flush_on(level);
		spdlog::set_default_logger(move(log));
		spdlog::set_pattern("[%Y-%m-%d %T.%e][%-16s:%-4#][%L]: %v");
	}

	// Per-save benchmark timing — fires regardless of which layers are enabled,
	// so we can A/B "all-off baseline" vs "all-on full" runs.
	static std::chrono::steady_clock::time_point g_benchSaveStart;

	void F4SEAPI MessageHandler(F4SE::MessagingInterface::Message* a_message)
	{
		if (!a_message) return;

		switch (a_message->type) {
		case F4SE::MessagingInterface::kGameDataReady:
			logger::info("Game data ready — FastSavingFallout active");
			break;
		case F4SE::MessagingInterface::kPreLoadGame:
			FastSave::SaveIOAccelerator::SetLoadingActive(true);
			// Drop string-table cache: a fresh load may bring in different
			// strings, and indices in the loaded save have no relation to
			// our prior session's cache.
			FastSave::StringTableCache::Reset();
			break;
		case F4SE::MessagingInterface::kPostLoadGame:
			FastSave::SaveIOAccelerator::SetLoadingActive(false);
			break;
		case F4SE::MessagingInterface::kPreSaveGame:
			g_benchSaveStart = std::chrono::steady_clock::now();
			FastSave::SaveCompression::ResetMetrics();
			// Spawn bg thread for VM serialization
			FastSave::AsyncVMSerializer::OnPreSave();
			break;
		case F4SE::MessagingInterface::kPostSaveGame:
			FastSave::AsyncVMSerializer::OnPostSave();

			if (Settings::showStats) {
				const auto totalMs = std::chrono::duration<double, std::milli>(
					std::chrono::steady_clock::now() - g_benchSaveStart).count();
				const auto& vmM = FastSave::AsyncVMSerializer::GetMetrics();
				const auto stM = FastSave::StringTableCache::GetMetrics();
				const auto czM = FastSave::SaveCompression::GetMetrics();

				const bool ioOn = Settings::IOAccel::enableSaveAccel
				               || Settings::IOAccel::accelerateGameSaves
				               || Settings::IOAccel::accelerateCosaves;
				const bool seamlessOn = Settings::Seamless::enable;

				logger::info(
					"[bench] total={:.1f}ms bg_ran={} bg_work={:.2f}ms bg_wait={:.2f}ms "
					"splice={:.2f}ms presave={:.2f}ms gc={:.2f}ms stwrite={:.2f}ms "
					"compress={:.2f}ms({} calls, {}->{} KB) vm_bytes={} "
					"st_size={} st_hits={} st_misses={} ioaccel={} seamless={}",
					totalMs,
					vmM.lastBgRan ? "yes" : "no",
					vmM.lastBgWorkMs, vmM.lastBgWaitMs, vmM.lastSpliceMs,
					vmM.lastPreSaveMs, vmM.lastGCMs, stM.lastWriteMs,
					czM.totalMs, czM.calls, czM.bytesIn >> 10, czM.bytesOut >> 10,
					vmM.lastBgBytes,
					stM.cacheSize, stM.hits, stM.misses,
					ioOn ? "on" : "off",
					seamlessOn ? "on" : "off");
			}
			break;
		}
	}
}

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Query(
	const F4SE::QueryInterface* a_f4se, F4SE::PluginInfo* a_info)
{
	if (!a_f4se || !a_info) return false;

	OpenLog();

	a_info->infoVersion = F4SE::PluginInfo::kVersion;
	a_info->name = Plugin::NAME.data();
	a_info->version = Plugin::VERSION[0];

	if (a_f4se->IsEditor()) {
		logger::critical("Loading into editor, aborting.");
		return false;
	}

	return true;
}

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Load(const F4SE::LoadInterface* a_f4se)
{
	if (!a_f4se) return false;

	F4SE::Init(a_f4se);

	logger::info("{} v{}.{}.{} [{} {}] is loading",
		Plugin::NAME, Plugin::VERSION[0], Plugin::VERSION[1], Plugin::VERSION[2],
		__DATE__, __TIME__);

	const auto ver = Module::get().version();
	logger::info("Detected runtime: Fallout 4{} (v{}).",
		Module::IsVR() ? " VR" : "", ver.string());

	if (ver < RUNTIME_VERSION_MIN || RUNTIME_VERSION_MAX < ver) {
		logger::critical("Runtime version is not supported, aborting.");
		return false;
	}

	const auto messaging = F4SE::GetMessagingInterface();
	if (!messaging || !messaging->RegisterListener(MessageHandler)) {
		logger::critical("Failed to get message interface, aborting.");
		return false;
	}

	Settings::Load();
	F4SE::AllocTrampoline(TRAMPOLINE_SIZE);
	OnModuleLoad();

	return true;
}

F4SE_EXPORT auto F4SEPlugin_Version = []() noexcept {
	F4SE::PluginVersionData data{};
	data.PluginName(Plugin::NAME);
	data.PluginVersion(Plugin::VERSION);
	data.AuthorName("FastSavingFallout");
	data.UsesAddressLibrary(true);
	data.UsesSigScanning(false);
	data.IsLayoutDependent(false);
	data.HasNoStructUse(true);
	data.CompatibleVersions({
		F4SE::RUNTIME_1_10_163,
		F4SE::RUNTIME_1_10_984,
		REL::Version{ 1, 11, 191, 0 },
		REL::Version{ 1, 11, 221, 0 },  // fully supported (all offsets mapped)
	});
	return data;
}();
