#include "PCH.h"
#include "FormIDMapLock.h"
#include "Settings.h"

#include <MinHook.h>
#include <intrin.h>

namespace FastSave
{
	std::uintptr_t FormIDMapLock::ResolveAddress()
	{
		const auto base = REL::Module::get().base();
		const auto ver  = REL::Module::get().version();

		// EXACT version match only. An unknown runtime returns 0 → the hook is
		// skipped and the layer disables itself. Feeding a near-version's
		// offset (e.g. 1.11.191's to 1.11.221) would hook the wrong code and
		// corrupt saves — confirmed: 1.11.221 shifted these functions.
		if (REL::Module::IsVR()) {
			return base + 0xD249D0;                          // VR 1.2.72
		}
		if (ver == REL::Version{ 1, 11, 221, 0 }) {
			return base + 0xBEA7B0;                          // AE 1.11.221 (symbol-confirmed via SetNumericID caller)
		}
		if (ver == REL::Version{ 1, 11, 191, 0 }) {
			return base + 0xBEA620;                          // AE 1.11.191
		}
		if (ver == REL::Version{ 1, 10, 984, 0 }) {
			return base + 0xB694A0;                          // NG 1.10.984
		}
		if (ver == REL::Version{ 1, 10, 980, 0 }) {
			return base + 0xB690F0;                          // NG 1.10.980 (distinct from 984)
		}
		if (ver == REL::Version{ 1, 10, 163, 0 }) {
			return base + 0xCDB160;                          // OG
		}
		return 0;  // unknown
	}

	std::uint32_t FormIDMapLock::DetourAddFormID(void* thiz, std::uint32_t formID)
	{
		while (g_lock.test_and_set(std::memory_order_acquire)) {
			_mm_pause();
		}
		const auto result = g_origAddFormID(thiz, formID);
		g_lock.clear(std::memory_order_release);
		return result;
	}

	void FormIDMapLock::Install()
	{
		if (g_installed.load()) return;
		if (!Settings::SafetyLock::enable) {
			logger::info("FormIDMapLock: Disabled by config");
			return;
		}

		// MH_Initialize is idempotent across modules: SaveIOAccelerator may have
		// initialized it first, in which case we get MH_ERROR_ALREADY_INITIALIZED
		// — that's fine, we share the global hook table.
		const auto initStatus = MH_Initialize();
		if (initStatus != MH_OK && initStatus != MH_ERROR_ALREADY_INITIALIZED) {
			logger::error("FormIDMapLock: MH_Initialize failed ({})", static_cast<int>(initStatus));
			return;
		}

		const auto target = ResolveAddress();
		const auto ver    = REL::Module::get().version();
		if (!target) {
			logger::warn("FormIDMapLock: No AddFormID offset for runtime v{} — "
				"safety lock disabled (bg VM saves will be disabled too)", ver.string());
			return;
		}
		logger::info("FormIDMapLock: Hooking AddFormID @ 0x{:X} (runtime v{})",
			target, ver.string());

		if (MH_CreateHook(
				reinterpret_cast<void*>(target),
				reinterpret_cast<void*>(&DetourAddFormID),
				reinterpret_cast<void**>(&g_origAddFormID)) != MH_OK) {
			logger::error("FormIDMapLock: MH_CreateHook failed");
			return;
		}

		if (MH_EnableHook(reinterpret_cast<void*>(target)) != MH_OK) {
			logger::error("FormIDMapLock: MH_EnableHook failed");
			return;
		}

		g_installed.store(true);
		logger::info("FormIDMapLock: Installed");
	}

	void FormIDMapLock::Uninstall()
	{
		if (!g_installed.load()) return;
		const auto target = ResolveAddress();
		MH_DisableHook(reinterpret_cast<void*>(target));
		MH_RemoveHook(reinterpret_cast<void*>(target));
		g_installed.store(false);
	}
}
