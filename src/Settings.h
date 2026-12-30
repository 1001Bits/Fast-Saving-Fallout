#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <filesystem>

// ── User configuration ───────────────────────────────────────────────────────
// Data/F4SE/Plugins/FastSavingFallout.ini — three switches, nothing to tune.
//
//   bShowStats     — log a timing line for every save/load
//   bBenchmarkMode — disable ALL acceleration, keep the timing (vanilla A/B)
//   bSafetyChecks  — keep acceleration, byte-verify every save against the
//                    engine's own output (bg memcmp + file read-back + cosave
//                    structure walk); ~vanilla-speed saves while enabled
//
// Everything below the user block is internal and derived from those three.

struct Settings
{
	// ── user-facing (INI) ────────────────────────────────────────────────────
	inline static bool showStats{ false };
	inline static bool benchmarkMode{ false };
	inline static bool safetyChecks{ false };

	// ── internal, derived in Load() — consumed by the layers ─────────────────
	struct IOAccel
	{
		inline static bool enableSaveAccel{ true };
		inline static bool enableLoadAccel{ true };
		inline static bool accelerateCosaves{ true };
		inline static bool accelerateGameSaves{ true };
		inline static int  bufferSizeMB{ 256 };
		// FILE_FLAG_WRITE_THROUGH on save handles. Vanilla doesn't use it (the
		// OS cache survives a game crash, just not power loss) and it costs
		// 5-10ms per file, so it stays off. Internal — not user-configurable.
		inline static bool writeThrough{ false };
	};

	struct Seamless
	{
		inline static bool enable{ true };
		inline static int  vmBufferSizeMB{ 64 };
		inline static bool cacheStringTable{ true };
		// Copy main-thread engine-TLS to the bg thread. Crashes AE when on;
		// the loader-allocated fresh TLS is sufficient everywhere. Keep off.
		inline static bool tlsRedirect{ false };
	};

	struct SafetyLock
	{
		inline static bool enable{ true };
	};

	struct Profiling
	{
		inline static bool verboseLogging{ false };
		inline static bool benchmarkMode{ false };
		inline static bool verifyBgBytes{ false };
		inline static bool verifyFileBytes{ false };
	};

	static void Load()
	{
		// Resolve the INI next to the game executable — CWD is unreliable
		// under mod managers.
		wchar_t exePath[MAX_PATH]{};
		::GetModuleFileNameW(nullptr, exePath, MAX_PATH);
		const auto ini =
			std::filesystem::path(exePath).parent_path() / "Data" / "F4SE" / "Plugins" / "FastSavingFallout.ini";

		const auto readBool = [&](const wchar_t* key, bool def) {
			return ::GetPrivateProfileIntW(L"Settings", key, def ? 1 : 0, ini.c_str()) != 0;
		};

		showStats     = readBool(L"bShowStats", false);
		benchmarkMode = readBool(L"bBenchmarkMode", false);
		safetyChecks  = readBool(L"bSafetyChecks", false);

		// Benchmark wins if both are set — verification needs acceleration on.
		if (benchmarkMode && safetyChecks) {
			logger::warn("Settings: bBenchmarkMode and bSafetyChecks both set — ignoring bSafetyChecks");
			safetyChecks = false;
		}
		// Both special modes imply stats, otherwise they'd be silent.
		if (benchmarkMode || safetyChecks) showStats = true;

		// ── derive internals ──
		const bool accel = !benchmarkMode;
		IOAccel::enableSaveAccel     = accel;
		IOAccel::enableLoadAccel     = accel;
		IOAccel::accelerateCosaves   = accel;
		IOAccel::accelerateGameSaves = accel;
		Seamless::enable             = accel;
		Seamless::cacheStringTable   = accel;
		SafetyLock::enable           = accel;  // only needed while bg saves run

		Profiling::benchmarkMode   = benchmarkMode;
		Profiling::verifyBgBytes   = safetyChecks;
		Profiling::verifyFileBytes = safetyChecks;

		logger::info("Settings: mode={} stats={} (ini: {})",
			benchmarkMode ? "BENCHMARK (acceleration off)" :
			safetyChecks  ? "SAFETY (accelerated + byte-verified)" :
			                "full speed",
			showStats ? "on" : "off",
			std::filesystem::exists(ini) ? "loaded" : "absent, defaults");
	}
};
