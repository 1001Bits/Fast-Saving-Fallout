#include "PCH.h"
#include "SaveIOAccelerator.h"
#include "F4SESerializationHook.h"
#include "Settings.h"

#include <MinHook.h>

namespace FastSave
{
	// ── Singleton ────────────────────────────────────────────────────────────

	SaveIOAccelerator::SaveIOAccelerator()
		: saveBuffer_(static_cast<size_t>(Settings::IOAccel::bufferSizeMB) * 1024 * 1024),
		  cosaveBuffer_(16 * 1024 * 1024),
		  loadBuffer_(static_cast<size_t>(Settings::IOAccel::bufferSizeMB) * 1024 * 1024),
		  cosaveLoadBuffer_(16 * 1024 * 1024)
	{
	}

	SaveIOAccelerator::~SaveIOAccelerator() { Uninstall(); }

	SaveIOAccelerator& SaveIOAccelerator::GetSingleton()
	{
		static SaveIOAccelerator instance;
		return instance;
	}

	// ── Install / Uninstall ──────────────────────────────────────────────────

	bool SaveIOAccelerator::Install()
	{
		if (installed_) return true;
		if (!Settings::IOAccel::enableSaveAccel && !Settings::IOAccel::enableLoadAccel) {
			logger::info("SaveIOAccelerator: Disabled by config");
			return true;
		}

		// MH_Initialize is shared with FormIDMapLock — tolerate already-initialized.
		const auto initStatus = MH_Initialize();
		if (initStatus != MH_OK && initStatus != MH_ERROR_ALREADY_INITIALIZED) {
			logger::error("SaveIOAccelerator: MH_Initialize failed ({})",
				static_cast<int>(initStatus));
			return false;
		}

		// Track which hook targets we've created so we can roll back on partial
		// failure. We deliberately don't use MH_ALL_HOOKS for disable/uninit —
		// other modules (FormIDMapLock) share the global MinHook state.
		struct HookEntry { void* target; const char* name; };
		std::vector<HookEntry> created;

		bool ok = true;

		auto hook = [&](auto target, auto detour, auto* orig, const char* name) {
			void* targetPtr = reinterpret_cast<void*>(target);
			if (MH_CreateHook(targetPtr,
					reinterpret_cast<void*>(detour),
					reinterpret_cast<void**>(orig)) != MH_OK) {
				logger::error("SaveIOAccelerator: Failed to hook {}", name);
				ok = false;
				return;
			}
			created.push_back({ targetPtr, name });
		};

		// Vectored exception handler for lazy VirtualBuffer commits.
		// Register it AFTER hook creation so a failed Install doesn't leak the
		// VEH on top of failed hooks; if any hook fails we tear down cleanly.
		hook(&::CreateFileW,     &detail::HookedCreateFileW_Impl,     &origCreateFileW_,    "CreateFileW");
		hook(&::CreateFileA,     &detail::HookedCreateFileA_Impl,     &origCreateFileA_,    "CreateFileA");
		hook(&::WriteFile,       &detail::HookedWriteFile_Impl,       &origWriteFile_,      "WriteFile");
		hook(&::ReadFile,        &detail::HookedReadFile_Impl,        &origReadFile_,       "ReadFile");
		hook(&::CloseHandle,     &detail::HookedCloseHandle_Impl,     &origCloseHandle_,    "CloseHandle");
		hook(&::SetFilePointer,  &detail::HookedSetFilePointer_Impl,  &origSetFilePointer_, "SetFilePointer");
		hook(&::SetFilePointerEx,&detail::HookedSetFilePointerEx_Impl,&origSetFilePointerEx_,"SetFilePointerEx");

		if (ok) {
			vehHandle_ = AddVectoredExceptionHandler(1, detail::ExceptionHandler_Impl);
			if (!vehHandle_) {
				logger::error("SaveIOAccelerator: Failed to register VEH");
				ok = false;
			}
		}

		if (ok) {
			// Enable only the hooks we created — never MH_ALL_HOOKS, which
			// would also flip hooks owned by other modules.
			for (const auto& h : created) {
				if (MH_EnableHook(h.target) != MH_OK) {
					logger::error("SaveIOAccelerator: Failed to enable {}", h.name);
					ok = false;
					break;
				}
			}
		}

		if (!ok) {
			// Rollback: remove any hooks we created and unregister VEH.
			for (const auto& h : created) {
				MH_DisableHook(h.target);
				MH_RemoveHook(h.target);
			}
			if (vehHandle_) {
				RemoveVectoredExceptionHandler(vehHandle_);
				vehHandle_ = nullptr;
			}
			return false;
		}

		// Cache hooked targets for symmetric uninstall.
		hookedTargets_.clear();
		hookedTargets_.reserve(created.size());
		for (const auto& h : created) hookedTargets_.push_back(h.target);

		installed_ = true;
		logger::info("SaveIOAccelerator: Installed (save={}, load={}, buffer={}MB)",
			Settings::IOAccel::enableSaveAccel,
			Settings::IOAccel::enableLoadAccel,
			Settings::IOAccel::bufferSizeMB);
		return true;
	}

	void SaveIOAccelerator::Uninstall()
	{
		if (!installed_) return;
		// Disable only our own hooks — other modules (FormIDMapLock) may still
		// be live and own other hooks in MinHook's global table.
		for (auto* target : hookedTargets_) {
			MH_DisableHook(target);
			MH_RemoveHook(target);
		}
		hookedTargets_.clear();
		// Don't call MH_Uninitialize: FormIDMapLock may still hold hooks.
		if (vehHandle_) {
			RemoveVectoredExceptionHandler(vehHandle_);
			vehHandle_ = nullptr;
		}
		installed_ = false;
		logger::info("SaveIOAccelerator: Uninstalled");
	}

	// ── Load window gating ──────────────────────────────────────────────────

	void SaveIOAccelerator::SetLoadingActive(bool active)
	{
		loadingActive_.store(active, std::memory_order_release);
		if (active) {
			F4SESerializationHook::OnLoadBegin();
		} else {
			F4SESerializationHook::OnLoadEnd();
		}
	}

	// ── Path detection ───────────────────────────────────────────────────────

	// Lowercase-compare suffix without allocating: walks the last `suffix.size()`
	// chars of `path` and compares case-insensitively. Hot path on every CreateFile
	// / WriteFile, so the prior allocate-and-transform implementation was wasteful.
	static bool EndsWithI(std::wstring_view path, std::wstring_view suffix)
	{
		if (path.size() < suffix.size()) return false;
		const auto offset = path.size() - suffix.size();
		for (size_t i = 0; i < suffix.size(); ++i) {
			if (::towlower(path[offset + i]) != ::towlower(suffix[i])) return false;
		}
		return true;
	}

	bool SaveIOAccelerator::IsSaveFilePath(const std::wstring& path)
	{
		if (path.size() < 5) return false;

		if (Settings::IOAccel::accelerateGameSaves) {
			// .fos.tmp — save writes (engine writes tmp then renames)
			if (EndsWithI(path, L".fos.tmp"))
				return true;
			// .fos — load reads, ONLY during an active load window.
			// The engine opens .fos files multiple times for metadata reads
			// outside of actual loads; intercepting those causes infinite load screens.
			if (EndsWithI(path, L".fos") &&
				loadingActive_.load(std::memory_order_acquire))
				return true;
		}
		if (Settings::IOAccel::accelerateCosaves) {
			// When F4SESerializationHook is active, we skip .f4se at the I/O level
			// because the API-level hooks already handle it.
			if (EndsWithI(path, L".f4se") && !F4SESerializationHook::IsActive())
				return true;
		}
		return false;
	}

	static bool IsCosavePath(const std::wstring& path)
	{
		return EndsWithI(path, L".f4se");
	}

	std::wstring SaveIOAccelerator::ToWide(const char* str)
	{
		if (!str) return {};
		int len = MultiByteToWideChar(CP_ACP, 0, str, -1, nullptr, 0);
		if (len <= 1) return {};
		std::wstring result(len - 1, 0);
		MultiByteToWideChar(CP_ACP, 0, str, -1, result.data(), len);
		return result;
	}

	// ── VEH for lazy commit ──────────────────────────────────────────────────

	LONG WINAPI detail::ExceptionHandler_Impl(EXCEPTION_POINTERS* info)
	{
		if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
			return EXCEPTION_CONTINUE_SEARCH;

		void* fault = reinterpret_cast<void*>(info->ExceptionRecord->ExceptionInformation[1]);
		auto& self = SaveIOAccelerator::GetSingleton();

		if (self.saveBuffer_.HandlePageFault(fault)) return EXCEPTION_CONTINUE_EXECUTION;
		if (self.cosaveBuffer_.HandlePageFault(fault)) return EXCEPTION_CONTINUE_EXECUTION;
		if (self.loadBuffer_.HandlePageFault(fault)) return EXCEPTION_CONTINUE_EXECUTION;
		if (self.cosaveLoadBuffer_.HandlePageFault(fault)) return EXCEPTION_CONTINUE_EXECUTION;

		return EXCEPTION_CONTINUE_SEARCH;
	}

	// ── CreateFileW hook ─────────────────────────────────────────────────────

	// Shared by the CreateFileA/W hooks. Registers a freshly opened save handle
	// for write buffering, or pre-reads a load file so subsequent ReadFile calls
	// are served from memory. The A and W hooks MUST stay behaviorally identical:
	// MO2-managed installs open saves through CreateFileA.
	void SaveIOAccelerator::TrackOpenedFile(HANDLE h, const std::wstring& path, DWORD dwAccess, bool trackLoads)
	{
		auto& self = GetSingleton();
		std::unique_lock lock(self.mutex_);

		const bool writing = (dwAccess & GENERIC_WRITE) || (dwAccess & FILE_GENERIC_WRITE);
		const bool reading = (dwAccess & GENERIC_READ)  || (dwAccess & FILE_GENERIC_READ);

		if (writing && Settings::IOAccel::enableSaveAccel) {
			bool isCosave = IsCosavePath(path);
			auto& af = isCosave ? self.activeCosave_ : self.activeSave_;
			auto& buf = isCosave ? self.cosaveBuffer_ : self.saveBuffer_;

			if (af.handle != INVALID_HANDLE_VALUE) {
				if (Settings::Profiling::verboseLogging)
					logger::warn("SaveIOAccelerator: Concurrent {} save, falling back",
						isCosave ? "cosave" : "game");
				return;
			}
			af.path = path;
			af.filePointer = 0;
			af.callCount = 0;
			af.startTime = std::chrono::steady_clock::now();

			if (!Settings::Profiling::benchmarkMode) {
				buf.Reset();
			}

			// Publish the handle LAST — the lock-free fast paths in the I/O hooks
			// read it without mutex_, so all other tracking state must be visible
			// before the handle match can succeed.
			af.handle.store(h, std::memory_order_release);

			if (Settings::Profiling::verboseLogging) {
				logger::info("SaveIOAccelerator: Tracking SAVE {}{}",
					std::string(path.begin(), path.end()),
					Settings::Profiling::benchmarkMode ? " [BENCHMARK - passthrough]" : "");
			}
		}
		else if (reading && trackLoads && Settings::IOAccel::enableLoadAccel) {
			bool isCosave = IsCosavePath(path);
			auto& af = isCosave ? self.activeCosaveLoad_ : self.activeLoad_;
			auto& buf = isCosave ? self.cosaveLoadBuffer_ : self.loadBuffer_;

			if (af.handle != INVALID_HANDLE_VALUE) {
				if (Settings::Profiling::verboseLogging)
					logger::warn("SaveIOAccelerator: Concurrent {} load, falling back",
						isCosave ? "cosave" : "game");
				return;
			}

			// Pre-read the entire file into our buffer
			LARGE_INTEGER fileSize;
			if (GetFileSizeEx(h, &fileSize) && fileSize.QuadPart > 0) {
				auto sz = static_cast<size_t>(fileSize.QuadPart);
				buf.Reset();
				buf.EnsureCommitted(sz);

				DWORD bytesRead = 0;
				if (origReadFile_(h, buf.Data(),
						static_cast<DWORD>(sz), &bytesRead, nullptr)) {
					buf.SetSize(bytesRead);
				} else {
					logger::warn("SaveIOAccelerator: Pre-read failed, falling back");
					return;
				}

				origSetFilePointer_(h, 0, nullptr, FILE_BEGIN);
			}

			af.path = path;
			af.filePointer = 0;
			af.callCount = 0;
			af.startTime = std::chrono::steady_clock::now();
			af.handle.store(h, std::memory_order_release);

			if (Settings::Profiling::verboseLogging) {
				logger::info("SaveIOAccelerator: Tracking LOAD{} {} ({} bytes)",
					isCosave ? " COSAVE" : "",
					std::string(path.begin(), path.end()), buf.Size());
			}
		}
	}

	HANDLE WINAPI detail::HookedCreateFileW_Impl(
		LPCWSTR lpFileName, DWORD dwAccess, DWORD dwShare,
		LPSECURITY_ATTRIBUTES lpSA, DWORD dwDisposition,
		DWORD dwFlags, HANDLE hTemplate)
	{
		// Optionally add write-through for save writes (off by default — vanilla
		// relies on the OS write cache, which survives a game crash).
		DWORD modifiedFlags = dwFlags;
		if (lpFileName && Settings::IOAccel::writeThrough) {
			std::wstring checkPath(lpFileName);
			if (SaveIOAccelerator::IsSaveFilePath(checkPath)) {
				const bool writing = (dwAccess & GENERIC_WRITE) || (dwAccess & FILE_GENERIC_WRITE);
				if (writing && !Settings::Profiling::benchmarkMode) {
					modifiedFlags |= FILE_FLAG_WRITE_THROUGH;
				}
			}
		}

		HANDLE h = SaveIOAccelerator::origCreateFileW_(lpFileName, dwAccess, dwShare,
			lpSA, dwDisposition, modifiedFlags, hTemplate);

		if (h == INVALID_HANDLE_VALUE || !lpFileName) return h;

		std::wstring path(lpFileName);

		if (Settings::Profiling::verboseLogging) {
			auto pathStr = std::string(path.begin(), path.end());
			if (pathStr.find("Save") != std::string::npos ||
				pathStr.find("save") != std::string::npos ||
				pathStr.find(".fos") != std::string::npos ||
				pathStr.find(".f4se") != std::string::npos) {
				logger::info("SaveIOAccelerator: CreateFileW '{}' access=0x{:X} isSave={}",
					pathStr, dwAccess, SaveIOAccelerator::IsSaveFilePath(path));
			}
		}

		if (!SaveIOAccelerator::IsSaveFilePath(path)) return h;

		SaveIOAccelerator::TrackOpenedFile(h, path, dwAccess, /*trackLoads=*/true);
		return h;
	}

	HANDLE WINAPI detail::HookedCreateFileA_Impl(
		LPCSTR lpFileName, DWORD dwAccess, DWORD dwShare,
		LPSECURITY_ATTRIBUTES lpSA, DWORD dwDisposition,
		DWORD dwFlags, HANDLE hTemplate)
	{
		if (lpFileName && Settings::Profiling::verboseLogging) {
			std::string pathStr(lpFileName);
			if (pathStr.find("Save") != std::string::npos ||
				pathStr.find("save") != std::string::npos ||
				pathStr.find(".fos") != std::string::npos ||
				pathStr.find(".f4se") != std::string::npos) {
				logger::info("SaveIOAccelerator: CreateFileA '{}' access=0x{:X}", pathStr, dwAccess);

				// Capture call stack for .fos.tmp WRITE operations
				bool isWrite = (dwAccess & GENERIC_WRITE) || (dwAccess & FILE_GENERIC_WRITE);
				if (isWrite && pathStr.find(".fos.tmp") != std::string::npos) {
					void* stack[32]{};
					USHORT frames = CaptureStackBackTrace(0, 32, stack, nullptr);
					auto base = reinterpret_cast<uintptr_t>(GetModuleHandleA("Fallout4.exe"));
					logger::info("=== SAVE CALL STACK ({} frames, base=0x{:X}) ===", frames, base);
					for (USHORT i = 0; i < frames; i++) {
						auto addr = reinterpret_cast<uintptr_t>(stack[i]);
						auto offset = addr - base;
						logger::info("  [{:2d}] 0x{:016X} (Fallout4.exe+0x{:X})", i, addr, offset);
					}
					logger::info("=== END STACK ===");
				}
			}
		}

		DWORD modifiedFlags = dwFlags;
		if (lpFileName && Settings::IOAccel::writeThrough) {
			auto checkWide = SaveIOAccelerator::ToWide(lpFileName);
			if (SaveIOAccelerator::IsSaveFilePath(checkWide)) {
				bool isWrite = (dwAccess & GENERIC_WRITE) || (dwAccess & FILE_GENERIC_WRITE);
				if (isWrite && !Settings::Profiling::benchmarkMode) {
					modifiedFlags |= FILE_FLAG_WRITE_THROUGH;
				}
			}
		}
		HANDLE h = SaveIOAccelerator::origCreateFileA_(lpFileName, dwAccess, dwShare,
			lpSA, dwDisposition, modifiedFlags, hTemplate);

		if (h == INVALID_HANDLE_VALUE || !lpFileName) return h;

		auto wide = SaveIOAccelerator::ToWide(lpFileName);
		if (!SaveIOAccelerator::IsSaveFilePath(wide)) return h;

		// Save-write tracking only on the A path (its long-verified behavior).
		// Load pre-reading via CreateFileA caused a mid-load crash when first
		// enabled — keep it off until tested in isolation.
		SaveIOAccelerator::TrackOpenedFile(h, wide, dwAccess, /*trackLoads=*/false);
		return h;
	}

	// ── WriteFile hook ───────────────────────────────────────────────────────

	BOOL WINAPI detail::HookedWriteFile_Impl(
		HANDLE hFile, LPCVOID lpBuffer, DWORD nBytes,
		LPDWORD lpBytesWritten, LPOVERLAPPED lpOverlapped)
	{
		auto& self = SaveIOAccelerator::GetSingleton();

		// Lock-free fast path: WriteFile fires for every file in the process.
		// Only enter the locked slow path when the handle might be tracked;
		// the match is re-verified under the lock.
		if (hFile != self.activeSave_.handle.load(std::memory_order_acquire) &&
			hFile != self.activeCosave_.handle.load(std::memory_order_acquire)) {
			return SaveIOAccelerator::origWriteFile_(hFile, lpBuffer, nBytes, lpBytesWritten, lpOverlapped);
		}

		// Check both game save and cosave handles
		auto tryBuffer = [&](auto& af, auto& buf) -> bool {
			std::unique_lock lock(self.mutex_);
			if (hFile != af.handle || af.handle == INVALID_HANDLE_VALUE) return false;

			af.callCount++;
			if (Settings::Profiling::benchmarkMode) return false;  // passthrough

			// Tee mode: mirror the write to the real file at the virtual
			// position so the on-disk file reflects the engine's exact op
			// sequence. CloseHandle then reads the file back and compares it
			// against our buffer — proving the virtualization is equivalent.
			if (Settings::Profiling::verifyFileBytes) {
				LARGE_INTEGER pos;
				pos.QuadPart = static_cast<LONGLONG>(af.filePointer);
				SaveIOAccelerator::origSetFilePointerEx_(hFile, pos, nullptr, FILE_BEGIN);
				DWORD teeWritten = 0;
				SaveIOAccelerator::origWriteFile_(hFile, lpBuffer, nBytes, &teeWritten, nullptr);
			}

			if (buf.WriteAt(af.filePointer, lpBuffer, nBytes)) {
				af.filePointer += nBytes;
				if (lpBytesWritten) *lpBytesWritten = nBytes;
				return true;
			}
			return false;
		};

		if (tryBuffer(self.activeSave_, self.saveBuffer_)) return TRUE;
		if (tryBuffer(self.activeCosave_, self.cosaveBuffer_)) return TRUE;

		return SaveIOAccelerator::origWriteFile_(hFile, lpBuffer, nBytes, lpBytesWritten, lpOverlapped);
	}

	// ── ReadFile hook ────────────────────────────────────────────────────────

	BOOL WINAPI detail::HookedReadFile_Impl(
		HANDLE hFile, LPVOID lpBuffer, DWORD nBytes,
		LPDWORD lpBytesRead, LPOVERLAPPED lpOverlapped)
	{
		auto& self = SaveIOAccelerator::GetSingleton();

		// Lock-free fast path — the game streams assets from many threads;
		// don't serialize every ReadFile in the process on our mutex.
		if (hFile != self.activeLoad_.handle.load(std::memory_order_acquire) &&
			hFile != self.activeCosaveLoad_.handle.load(std::memory_order_acquire)) {
			return SaveIOAccelerator::origReadFile_(hFile, lpBuffer, nBytes, lpBytesRead, lpOverlapped);
		}

		// Check both game load and cosave load handles
		auto tryRead = [&](auto& af, auto& buf) -> bool {
			std::unique_lock lock(self.mutex_);
			if (hFile != af.handle || af.handle == INVALID_HANDLE_VALUE) return false;

			size_t avail = buf.Size() - af.filePointer;
			size_t toRead = (nBytes < avail) ? nBytes : avail;
			if (toRead > 0 && buf.Read(lpBuffer, af.filePointer, toRead)) {
				// Tee mode: also read the real file at the same position and
				// compare against what we served from the pre-read buffer.
				if (Settings::Profiling::verifyFileBytes) {
					std::vector<std::uint8_t> real(toRead);
					LARGE_INTEGER pos;
					pos.QuadPart = static_cast<LONGLONG>(af.filePointer);
					SaveIOAccelerator::origSetFilePointerEx_(hFile, pos, nullptr, FILE_BEGIN);
					DWORD got = 0;
					const BOOL ok = SaveIOAccelerator::origReadFile_(
						hFile, real.data(), static_cast<DWORD>(toRead), &got, nullptr);
					if (!ok || got != toRead ||
						std::memcmp(real.data(), lpBuffer, toRead) != 0) {
						logger::error(
							"[fileverify] LOAD READ MISMATCH {} offset={} len={} got={} ok={}",
							std::string(af.path.begin(), af.path.end()),
							af.filePointer, toRead, got, !!ok);
					}
				}
				af.filePointer += toRead;
				af.callCount++;
				if (lpBytesRead) *lpBytesRead = static_cast<DWORD>(toRead);
				return true;
			}
			if (lpBytesRead) *lpBytesRead = 0;
			return true;  // EOF — still return TRUE, just 0 bytes read
		};

		if (tryRead(self.activeLoad_, self.loadBuffer_)) return TRUE;
		if (tryRead(self.activeCosaveLoad_, self.cosaveLoadBuffer_)) return TRUE;

		return SaveIOAccelerator::origReadFile_(hFile, lpBuffer, nBytes, lpBytesRead, lpOverlapped);
	}

	// ── SetFilePointer hook ──────────────────────────────────────────────────

	DWORD WINAPI detail::HookedSetFilePointer_Impl(
		HANDLE hFile, LONG lMove, PLONG lpMoveHigh, DWORD dwMethod)
	{
		auto& self = SaveIOAccelerator::GetSingleton();

		// Lock-free fast path for the overwhelmingly common non-tracked case.
		if (hFile != self.activeSave_.handle.load(std::memory_order_acquire) &&
			hFile != self.activeCosave_.handle.load(std::memory_order_acquire) &&
			hFile != self.activeLoad_.handle.load(std::memory_order_acquire) &&
			hFile != self.activeCosaveLoad_.handle.load(std::memory_order_acquire)) {
			return SaveIOAccelerator::origSetFilePointer_(hFile, lMove, lpMoveHigh, dwMethod);
		}

		// Compute the new position with signed arithmetic so negative seeks (relative
		// to current/end) don't wrap to SIZE_MAX. `dataSize` is the FILE_END base
		// (current data length); `maxPos` is the upper clamp. For write handles,
		// maxPos = Capacity() so the engine can skip-forward to reserve space for
		// a header it'll backfill later — F4SE's cosave format does exactly this.
		auto setVirtualPointer = [&](auto& af, size_t dataSize, size_t maxPos) -> DWORD {
			std::int64_t newPos = 0;
			const std::int64_t move = static_cast<std::int64_t>(lMove);  // sign-extend
			switch (dwMethod) {
			case FILE_BEGIN:   newPos = move; break;
			case FILE_CURRENT: newPos = static_cast<std::int64_t>(af.filePointer) + move; break;
			case FILE_END:     newPos = static_cast<std::int64_t>(dataSize) + move; break;
			}
			if (newPos < 0) newPos = 0;
			if (static_cast<std::uint64_t>(newPos) > maxPos)
				newPos = static_cast<std::int64_t>(maxPos);
			af.filePointer = static_cast<size_t>(newPos);
			if (lpMoveHigh) *lpMoveHigh = 0;
			return static_cast<DWORD>(newPos);
		};

		{
			// Exclusive lock — setVirtualPointer mutates af.filePointer.
			std::unique_lock lock(self.mutex_);
			if (hFile == self.activeSave_.handle && hFile != INVALID_HANDLE_VALUE)
				return setVirtualPointer(self.activeSave_, self.saveBuffer_.Size(), self.saveBuffer_.Capacity());
			if (hFile == self.activeCosave_.handle && hFile != INVALID_HANDLE_VALUE)
				return setVirtualPointer(self.activeCosave_, self.cosaveBuffer_.Size(), self.cosaveBuffer_.Capacity());
			if (hFile == self.activeLoad_.handle && hFile != INVALID_HANDLE_VALUE)
				return setVirtualPointer(self.activeLoad_, self.loadBuffer_.Size(), self.loadBuffer_.Size());
			if (hFile == self.activeCosaveLoad_.handle && hFile != INVALID_HANDLE_VALUE)
				return setVirtualPointer(self.activeCosaveLoad_, self.cosaveLoadBuffer_.Size(), self.cosaveLoadBuffer_.Size());
		}

		// Not one of our tracked handles — pass through to original
		return SaveIOAccelerator::origSetFilePointer_(hFile, lMove, lpMoveHigh, dwMethod);
	}

	// ── SetFilePointerEx hook ────────────────────────────────────────────────

	BOOL WINAPI detail::HookedSetFilePointerEx_Impl(
		HANDLE hFile, LARGE_INTEGER liMove, PLARGE_INTEGER lpNewPos, DWORD dwMethod)
	{
		auto& self = SaveIOAccelerator::GetSingleton();

		// Lock-free fast path for the overwhelmingly common non-tracked case.
		if (hFile != self.activeSave_.handle.load(std::memory_order_acquire) &&
			hFile != self.activeCosave_.handle.load(std::memory_order_acquire) &&
			hFile != self.activeLoad_.handle.load(std::memory_order_acquire) &&
			hFile != self.activeCosaveLoad_.handle.load(std::memory_order_acquire)) {
			return SaveIOAccelerator::origSetFilePointerEx_(hFile, liMove, lpNewPos, dwMethod);
		}

		// Same signed-arithmetic + clamp pattern as HookedSetFilePointer_Impl —
		// dataSize is the FILE_END base, maxPos is the upper clamp (Capacity for
		// writes so the engine can skip-forward for header backfill).
		auto setVirtualPointerEx = [&](auto& af, size_t dataSize, size_t maxPos) -> BOOL {
			std::int64_t newPos = 0;
			const std::int64_t move = liMove.QuadPart;  // already signed
			switch (dwMethod) {
			case FILE_BEGIN:   newPos = move; break;
			case FILE_CURRENT: newPos = static_cast<std::int64_t>(af.filePointer) + move; break;
			case FILE_END:     newPos = static_cast<std::int64_t>(dataSize) + move; break;
			}
			if (newPos < 0) newPos = 0;
			if (static_cast<std::uint64_t>(newPos) > maxPos)
				newPos = static_cast<std::int64_t>(maxPos);
			af.filePointer = static_cast<size_t>(newPos);
			if (lpNewPos) lpNewPos->QuadPart = newPos;
			return TRUE;
		};

		{
			// Exclusive lock — setVirtualPointerEx mutates af.filePointer.
			std::unique_lock lock(self.mutex_);
			if (hFile == self.activeSave_.handle && hFile != INVALID_HANDLE_VALUE)
				return setVirtualPointerEx(self.activeSave_, self.saveBuffer_.Size(), self.saveBuffer_.Capacity());
			if (hFile == self.activeCosave_.handle && hFile != INVALID_HANDLE_VALUE)
				return setVirtualPointerEx(self.activeCosave_, self.cosaveBuffer_.Size(), self.cosaveBuffer_.Capacity());
			if (hFile == self.activeLoad_.handle && hFile != INVALID_HANDLE_VALUE)
				return setVirtualPointerEx(self.activeLoad_, self.loadBuffer_.Size(), self.loadBuffer_.Size());
			if (hFile == self.activeCosaveLoad_.handle && hFile != INVALID_HANDLE_VALUE)
				return setVirtualPointerEx(self.activeCosaveLoad_, self.cosaveLoadBuffer_.Size(), self.cosaveLoadBuffer_.Size());
		}

		return SaveIOAccelerator::origSetFilePointerEx_(hFile, liMove, lpNewPos, dwMethod);
	}

	// ── Thread priority boost for save flush ─────────────────────────────

	struct ThreadPriorityBoost
	{
		int originalPriority;
		ThreadPriorityBoost() {
			originalPriority = GetThreadPriority(GetCurrentThread());
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
		}
		~ThreadPriorityBoost() {
			SetThreadPriority(GetCurrentThread(), originalPriority);
		}
	};

	// ── Verification helpers ─────────────────────────────────────────────────

	// Structural validation of an F4SE cosave in our buffer, run before every
	// flush. Walks header → plugin headers → chunk chain and checks that all
	// lengths are consistent and sum exactly to the buffer size. Catches
	// truncation/overwrite bugs at save time with a loud log, instead of a
	// silent hang in F4SE's loader on the next load.
	//
	// Layout (F4SE Serialization.cpp):
	//   +0x00 'F4SE' magic
	//   +0x04 formatVersion, +0x08 f4seVersion, +0x0C runtimeVersion
	//   +0x10 numPlugins
	//   then per plugin: { uint32 uid, uint32 numChunks, uint32 length }
	//   then per chunk:  { uint32 type, uint32 version, uint32 length } + data
	static bool ValidateCosaveStructure(const VirtualBuffer& buf, const std::wstring& path)
	{
		const auto* d = buf.Data();
		const std::size_t n = buf.Size();
		const auto pathStr = std::string(path.begin(), path.end());

		auto fail = [&](const char* what, std::size_t at) {
			logger::error("[cosave-verify] STRUCTURE INVALID ({} at offset {}) size={} {}",
				what, at, n, pathStr);
			return false;
		};
		auto rd32 = [&](std::size_t off) {
			std::uint32_t v;
			std::memcpy(&v, d + off, 4);
			return v;
		};

		if (n < 20) return fail("file shorter than header", n);
		if (std::memcmp(d, "F4SE", 4) != 0) return fail("bad magic", 0);

		const auto numPlugins = rd32(0x10);
		std::size_t off = 0x14;
		std::uint32_t totalChunks = 0;

		for (std::uint32_t p = 0; p < numPlugins; ++p) {
			if (off + 12 > n) return fail("plugin header past EOF", off);
			const auto numChunks = rd32(off + 4);
			const auto length    = rd32(off + 8);
			const std::size_t dataStart = off + 12;
			if (length > n - dataStart) return fail("plugin length past EOF", off);

			std::size_t cur = dataStart;
			for (std::uint32_t c = 0; c < numChunks; ++c) {
				if (cur + 12 > n) return fail("chunk header past EOF", cur);
				const auto clen = rd32(cur + 8);
				if (clen > n - (cur + 12)) return fail("chunk length past EOF", cur);
				cur += 12 + clen;
			}
			if (cur != dataStart + length)
				return fail("chunk sizes disagree with plugin length", cur);
			off = cur;
			totalChunks += numChunks;
		}
		if (off != n) return fail("trailing bytes after last plugin", off);

		if (Settings::showStats) {
			logger::info("[cosave-verify] structure OK ({} plugins, {} chunks, {} bytes)",
				numPlugins, totalChunks, n);
		}
		return true;
	}

	// Tee-mode read-back: after the engine's exact op sequence was mirrored to
	// the real file and the handle closed, reopen the file and compare it
	// byte-for-byte against our buffer. A MATCH proves the virtualization
	// produced the same result as native I/O for this save. Uses the unhooked
	// originals throughout so the read-back can't recursively self-track.
	void SaveIOAccelerator::VerifyFileAgainstBuffer(
		const std::wstring& path, const VirtualBuffer& buf, const char* label)
	{
		const auto pathStr = std::string(path.begin(), path.end());

		HANDLE h = SaveIOAccelerator::origCreateFileW_(path.c_str(), GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h == INVALID_HANDLE_VALUE) {
			logger::warn("[fileverify] {} read-back open failed (err={}) {}",
				label, ::GetLastError(), pathStr);
			return;
		}

		LARGE_INTEGER fileSize{};
		if (!::GetFileSizeEx(h, &fileSize)) {
			logger::warn("[fileverify] {} GetFileSizeEx failed {}", label, pathStr);
			SaveIOAccelerator::origCloseHandle_(h);
			return;
		}

		const auto diskSize = static_cast<std::size_t>(fileSize.QuadPart);
		if (diskSize != buf.Size()) {
			logger::error("[fileverify] {} SIZE MISMATCH disk={} buffer={} {}",
				label, diskSize, buf.Size(), pathStr);
			SaveIOAccelerator::origCloseHandle_(h);
			return;
		}

		std::vector<std::uint8_t> disk(diskSize);
		DWORD got = 0;
		const BOOL ok = SaveIOAccelerator::origReadFile_(
			h, disk.data(), static_cast<DWORD>(diskSize), &got, nullptr);
		SaveIOAccelerator::origCloseHandle_(h);

		if (!ok || got != diskSize) {
			logger::warn("[fileverify] {} read-back failed (ok={}, got={}/{}) {}",
				label, !!ok, got, diskSize, pathStr);
			return;
		}

		if (std::memcmp(disk.data(), buf.Data(), diskSize) == 0) {
			logger::info("[fileverify] {} MATCH {} bytes byte-identical {}",
				label, diskSize, pathStr);
		} else {
			std::size_t diff = 0;
			while (diff < diskSize && disk[diff] == buf.Data()[diff]) ++diff;
			logger::error("[fileverify] {} BYTE DIFF first@{} disk=0x{:02X} buffer=0x{:02X} {}",
				label, diff, disk[diff], buf.Data()[diff], pathStr);
		}
	}

	// ── CloseHandle hook ─────────────────────────────────────────────────────

	BOOL WINAPI detail::HookedCloseHandle_Impl(HANDLE hObject)
	{
		auto& self = SaveIOAccelerator::GetSingleton();

		// Lock-free fast path — CloseHandle fires for every handle in the
		// process (files, events, threads, ...); only lock for tracked files.
		if (hObject != self.activeSave_.handle.load(std::memory_order_acquire) &&
			hObject != self.activeCosave_.handle.load(std::memory_order_acquire) &&
			hObject != self.activeLoad_.handle.load(std::memory_order_acquire) &&
			hObject != self.activeCosaveLoad_.handle.load(std::memory_order_acquire)) {
			return SaveIOAccelerator::origCloseHandle_(hObject);
		}

		// ── Flush save buffer ────────────────────────────────────────────
		{
			std::unique_lock lock(self.mutex_);
			if (hObject == self.activeSave_.handle && hObject != INVALID_HANDLE_VALUE) {
				auto elapsed = std::chrono::steady_clock::now() - self.activeSave_.startTime;
				BOOL result;

				if (Settings::Profiling::benchmarkMode) {
					lock.unlock();
					result = SaveIOAccelerator::origCloseHandle_(hObject);
				} else if (Settings::Profiling::verifyFileBytes) {
					// Tee mode: the file already contains every write, mirrored
					// passthrough at the engine's exact positions. Truncate to
					// the logical size, close, then read back and compare.
					auto bufferSize = self.saveBuffer_.Size();
					LARGE_INTEGER pos;
					pos.QuadPart = static_cast<LONGLONG>(bufferSize);
					SaveIOAccelerator::origSetFilePointerEx_(hObject, pos, nullptr, FILE_BEGIN);
					::SetEndOfFile(hObject);
					result = SaveIOAccelerator::origCloseHandle_(hObject);
					SaveIOAccelerator::VerifyFileAgainstBuffer(self.activeSave_.path, self.saveBuffer_, "SAVE");
				} else {
					ThreadPriorityBoost boost;
					auto bufferSize = self.saveBuffer_.Size();
					LARGE_INTEGER seekZero{};
					SaveIOAccelerator::origSetFilePointerEx_(hObject, seekZero, nullptr, FILE_BEGIN);
					DWORD written = 0;
					const BOOL writeOk = SaveIOAccelerator::origWriteFile_(hObject,
						self.saveBuffer_.Data(),
						static_cast<DWORD>(bufferSize), &written, nullptr);
					// Truncate file to actual data size (in case previous save was larger).
					// If truncation fails, the file may have stale tail bytes from a prior
					// save — that's a corrupted save. Refuse to close cleanly so the engine
					// notices, and log loudly.
					const BOOL truncOk = ::SetEndOfFile(hObject);
					if (!writeOk || written != static_cast<DWORD>(bufferSize) || !truncOk) {
						logger::error("SaveIOAccelerator: SAVE flush failed "
							"(write_ok={}, written={}/{}, trunc_ok={}) — save may be corrupt",
							!!writeOk, written, bufferSize, !!truncOk);
					}
					result = SaveIOAccelerator::origCloseHandle_(hObject);
				}

				double ms = std::chrono::duration<double, std::milli>(elapsed).count();
				self.metrics_.lastSaveTimeMs = ms;
				self.metrics_.lastSaveBytes = self.saveBuffer_.Size();
				self.metrics_.totalBufferedWriteCalls += self.activeSave_.callCount;
				self.metrics_.totalSaves.fetch_add(1);

				if (Settings::showStats) {
					const char* mode = Settings::Profiling::benchmarkMode ? "BASELINE"
						: Settings::Profiling::verifyFileBytes ? "VERIFY" : "ACCELERATED";
					logger::info("SaveIOAccelerator: [{}] SAVE {} — {:.1f}ms ({} write calls)",
						mode,
						std::string(self.activeSave_.path.begin(), self.activeSave_.path.end()),
						ms, self.activeSave_.callCount);
				}

				self.activeSave_.handle = INVALID_HANDLE_VALUE;
				if (!Settings::Profiling::benchmarkMode)
					self.saveBuffer_.Reset();

				return result;
			}
		}

		// ── Flush cosave buffer ──────────────────────────────────────────
		{
			std::unique_lock lock(self.mutex_);
			if (hObject == self.activeCosave_.handle && hObject != INVALID_HANDLE_VALUE) {
				auto elapsed = std::chrono::steady_clock::now() - self.activeCosave_.startTime;
				BOOL result;

				if (Settings::Profiling::benchmarkMode) {
					lock.unlock();
					result = SaveIOAccelerator::origCloseHandle_(hObject);
				} else {
					// Always-on structural check of the buffered cosave before it
					// reaches disk — catches truncation/overwrite bugs at save
					// time instead of a hang in F4SE's loader on the next load.
					ValidateCosaveStructure(self.cosaveBuffer_, self.activeCosave_.path);

					if (Settings::Profiling::verifyFileBytes) {
						// Tee mode: file already written passthrough; truncate,
						// close, read back, compare.
						auto bufferSize = self.cosaveBuffer_.Size();
						LARGE_INTEGER pos;
						pos.QuadPart = static_cast<LONGLONG>(bufferSize);
						SaveIOAccelerator::origSetFilePointerEx_(hObject, pos, nullptr, FILE_BEGIN);
						::SetEndOfFile(hObject);
						result = SaveIOAccelerator::origCloseHandle_(hObject);
						SaveIOAccelerator::VerifyFileAgainstBuffer(self.activeCosave_.path, self.cosaveBuffer_, "COSAVE");
					} else {
						ThreadPriorityBoost boost;
						auto bufferSize = self.cosaveBuffer_.Size();
						LARGE_INTEGER seekZero{};
						SaveIOAccelerator::origSetFilePointerEx_(hObject, seekZero, nullptr, FILE_BEGIN);
						DWORD written = 0;
						const BOOL writeOk = SaveIOAccelerator::origWriteFile_(hObject,
							self.cosaveBuffer_.Data(),
							static_cast<DWORD>(bufferSize), &written, nullptr);
						const BOOL truncOk = ::SetEndOfFile(hObject);
						if (!writeOk || written != static_cast<DWORD>(bufferSize) || !truncOk) {
							logger::error("SaveIOAccelerator: COSAVE flush failed "
								"(write_ok={}, written={}/{}, trunc_ok={}) — cosave may be corrupt",
								!!writeOk, written, bufferSize, !!truncOk);
						}
						result = SaveIOAccelerator::origCloseHandle_(hObject);
					}
				}

				double ms = std::chrono::duration<double, std::milli>(elapsed).count();
				self.metrics_.lastSaveTimeMs = ms;
				self.metrics_.lastSaveBytes = self.cosaveBuffer_.Size();
				self.metrics_.totalBufferedWriteCalls += self.activeCosave_.callCount;
				self.metrics_.totalSaves.fetch_add(1);

				if (Settings::showStats) {
					const char* mode = Settings::Profiling::benchmarkMode ? "BASELINE"
						: Settings::Profiling::verifyFileBytes ? "VERIFY" : "ACCELERATED";
					logger::info("SaveIOAccelerator: [{}] COSAVE {} — {:.1f}ms ({} write calls)",
						mode,
						std::string(self.activeCosave_.path.begin(), self.activeCosave_.path.end()),
						ms, self.activeCosave_.callCount);
				}

				self.activeCosave_.handle = INVALID_HANDLE_VALUE;
				if (!Settings::Profiling::benchmarkMode)
					self.cosaveBuffer_.Reset();

				return result;
			}
		}

		// ── Close load handles ───────────────────────────────────────────
		{
			std::unique_lock lock(self.mutex_);
			auto closeLoad = [&](auto& af, auto& buf, const char* label) -> std::optional<BOOL> {
				if (hObject != af.handle || af.handle == INVALID_HANDLE_VALUE)
					return std::nullopt;

				auto elapsed = std::chrono::steady_clock::now() - af.startTime;
				double ms = std::chrono::duration<double, std::milli>(elapsed).count();

				self.metrics_.lastLoadTimeMs = ms;
				self.metrics_.lastLoadBytes = buf.Size();
				self.metrics_.totalBufferedReadCalls += af.callCount;
				self.metrics_.totalLoads.fetch_add(1);

				if (Settings::showStats) {
					logger::info("SaveIOAccelerator: {} {} — {} bytes, {:.1f}ms ({} reads from buffer)",
						label,
						std::string(af.path.begin(), af.path.end()),
						buf.Size(), ms, af.callCount);
				}

				af.handle = INVALID_HANDLE_VALUE;
				buf.Reset();

				lock.unlock();
				return SaveIOAccelerator::origCloseHandle_(hObject);
			};

			auto r = closeLoad(self.activeLoad_, self.loadBuffer_, "LOAD");
			if (r.has_value()) return r.value();
			r = closeLoad(self.activeCosaveLoad_, self.cosaveLoadBuffer_, "LOAD COSAVE");
			if (r.has_value()) return r.value();
		}

		return SaveIOAccelerator::origCloseHandle_(hObject);
	}

}  // namespace FastSave
