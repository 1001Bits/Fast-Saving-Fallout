#include "PCH.h"
#include "AsyncVMSerializer.h"
#include "FormIDMapLock.h"
#include "Settings.h"

#include <RE/Bethesda/BSStorage.h>

#include <MinHook.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace FastSave
{
	// ── MallocBSStorage ────────────────────────────────────────────────────────

	// Hand-built vtable matching RE::BSStorage's 6 virtuals.
	// Because we never invoke the engine's vtable on this object (only OUR
	// vtable through MallocBSStorage::vptr), and the engine never `delete`s us
	// (we own lifetime via shared_ptr), the dtor slot can be a no-op.

	static const void* g_mallocBSStorageVTable[] = {
		reinterpret_cast<const void*>(&MallocBSStorage::ThunkDtor),         // 0
		reinterpret_cast<const void*>(&MallocBSStorage::ThunkGetSize),      // 1
		reinterpret_cast<const void*>(&MallocBSStorage::ThunkGetPosition),  // 2
		reinterpret_cast<const void*>(&MallocBSStorage::ThunkSeek),         // 3
		reinterpret_cast<const void*>(&MallocBSStorage::ThunkRead),         // 4
		reinterpret_cast<const void*>(&MallocBSStorage::ThunkWrite),        // 5
	};

	void MallocBSStorage::Init(std::size_t initialCapacity)
	{
		vptr      = g_mallocBSStorageVTable;
		refCount  = 1;
		pad0C     = 0;
		streamBuf = nullptr;
		flags18   = 0;  // usingStreambuffer = false

		capacity = initialCapacity ? initialCapacity : (64ull * 1024 * 1024);
		buffer   = static_cast<std::byte*>(std::malloc(capacity));
		size     = 0;
		position = 0;

		if (!buffer) {
			logger::critical("MallocBSStorage: malloc({}MB) failed", capacity >> 20);
			std::abort();
		}
	}

	void MallocBSStorage::Destroy()
	{
		if (buffer) {
			std::free(buffer);
			buffer = nullptr;
		}
	}

	void MallocBSStorage::EnsureCapacity(std::size_t additional)
	{
		if (position + additional <= capacity) return;

		std::size_t newCap = capacity ? capacity : (1ull << 20);
		while (newCap < position + additional) newCap *= 2;

		auto* newBuf = static_cast<std::byte*>(std::realloc(buffer, newCap));
		if (!newBuf) {
			logger::critical("MallocBSStorage: realloc({}MB) failed", newCap >> 20);
			std::abort();
		}
		buffer   = newBuf;
		capacity = newCap;
	}

	// ── vtable thunks ──────────────────────────────────────────────────────────

	void MallocBSStorage::ThunkDtor(MallocBSStorage* /*self*/, std::uint32_t /*flags*/)
	{
		// No-op — we own lifetime via shared_ptr.
	}

	std::size_t MallocBSStorage::ThunkGetSize(const MallocBSStorage* self)
	{
		return self->size;
	}

	std::size_t MallocBSStorage::ThunkGetPosition(const MallocBSStorage* self)
	{
		return self->position;
	}

	std::uint32_t MallocBSStorage::ThunkSeek(
		const MallocBSStorage* self, std::size_t offset, std::uint32_t mode)
	{
		// Overflow-safe seek: range-check before the add so an offset that would
		// wrap size_t is rejected rather than producing a small valid-looking
		// position. Engine offsets are normally tiny, but a buggy or malicious
		// caller must not be able to land position past capacity.
		std::size_t newPos = self->position;
		switch (mode) {
		case 0:  // begin
			newPos = offset;
			break;
		case 1:  // current
			if (offset > self->capacity || self->position > self->capacity - offset) return 1;
			newPos = self->position + offset;
			break;
		case 2:  // end
			if (offset > self->capacity || self->size > self->capacity - offset) return 1;
			newPos = self->size + offset;
			break;
		default:
			return 1;
		}
		if (newPos > self->capacity) return 1;
		self->position = newPos;
		return 0;
	}

	std::uint32_t MallocBSStorage::ThunkRead(
		const MallocBSStorage* self, std::size_t numBytes, std::byte* bytes)
	{
		if (self->position + numBytes > self->size) return 1;
		std::memcpy(bytes, self->buffer + self->position, numBytes);
		self->position += numBytes;
		return 0;
	}

	std::uint32_t MallocBSStorage::ThunkWrite(
		MallocBSStorage* self, std::size_t numBytes, const std::byte* bytes)
	{
		self->EnsureCapacity(numBytes);
		std::memcpy(self->buffer + self->position, bytes, numBytes);
		self->position += numBytes;
		if (self->position > self->size) self->size = self->position;
		return 0;
	}

	// ── Persistent bg worker ───────────────────────────────────────────────────
	//
	// Replaces std::async(std::launch::async, ...) which spawned a fresh OS
	// thread for every save (1-3ms thread-create overhead). Worker spins up
	// once at Install, then waits on a condition_variable until the next save
	// hands it a task via Submit().

	namespace
	{
		class BgWorker
		{
		public:
			~BgWorker()
			{
				// Static-destruction path (process exit / DLL unload). Joining
				// here can deadlock on the loader lock, and destroying a
				// joinable std::thread calls std::terminate — so signal stop
				// and detach. The worker is parked in cv_.wait and exits
				// almost immediately; the process is going away regardless.
				{
					std::lock_guard l(mu_);
					stop_ = true;
				}
				cv_.notify_one();
				if (thread_.joinable()) thread_.detach();
			}

			void Start()
			{
				if (running_) return;
				running_ = true;
				stop_ = false;
				thread_ = std::thread([this] { Run(); });
			}

			void Stop()
			{
				if (!running_) return;
				{
					std::lock_guard l(mu_);
					stop_ = true;
				}
				cv_.notify_one();
				if (thread_.joinable()) thread_.join();
				running_ = false;
			}

			std::future<bool> Submit(std::function<bool()> work)
			{
				std::lock_guard l(mu_);
				promise_ = std::promise<bool>();
				task_ = std::move(work);
				ready_ = true;
				cv_.notify_one();
				return promise_.get_future();
			}

		private:
			void Run()
			{
				for (;;) {
					std::unique_lock l(mu_);
					cv_.wait(l, [this] { return stop_ || ready_; });
					if (stop_) return;
					auto t = std::move(task_);
					ready_ = false;
					l.unlock();

					bool result = false;
					try { result = t(); }
					catch (...) { result = false; }
					promise_.set_value(result);
				}
			}

			std::thread             thread_;
			std::mutex              mu_;
			std::condition_variable cv_;
			std::function<bool()>   task_;
			std::promise<bool>      promise_;
			bool                    ready_{ false };
			bool                    stop_{ false };
			bool                    running_{ false };
		};

		BgWorker g_bgWorker;
	}

	// ── AsyncVMSerializer ──────────────────────────────────────────────────────

	// Bg VM serialization is only safe where (a) the IVMSaveLoadInterface
	// vtable resolves (verified present in each runtime's address library) and
	// (b) FormIDMapLock can install its race guard (AddFormID offset known).
	static bool SeamlessSupportedRuntime()
	{
		const auto ver = REL::Module::get().version();
		if (REL::Module::IsVR()) return true;                       // 1.2.72
		if (ver == REL::Version{ 1, 11, 221, 0 }) return true;      // AE 1.11.221
		if (ver == REL::Version{ 1, 11, 191, 0 }) return true;      // AE 1.11.191
		if (ver == REL::Version{ 1, 10, 984, 0 } ||
			ver == REL::Version{ 1, 10, 980, 0 }) return true;     // NG
		if (ver == REL::Version{ 1, 10, 163, 0 }) return true;     // OG
		return false;
	}

	void AsyncVMSerializer::Install()
	{
		if (g_installed.load()) return;
		if (!Settings::Seamless::enable) {
			logger::info("AsyncVMSerializer: Disabled by config");
			return;
		}
		if (!SeamlessSupportedRuntime()) {
			logger::warn("AsyncVMSerializer: Unsupported runtime v{} — bg VM "
				"serialization disabled (I/O + compression layers still active)",
				REL::Module::get().version().string());
			return;
		}

		// Vtable-hook IVMSaveLoadInterface::SaveGame (slot 1) on the
		// VirtualMachine's IVMSaveLoadInterface portion.  VTABLE_IDs.h declares
		// VTABLE::BSScript__Internal__VirtualMachine as a 4-element array, one
		// per inherited interface; index [2] is the IVMSaveLoadInterface vtable.
		REL::Relocation<std::uintptr_t> vtbl{
			RE::VTABLE::BSScript__Internal__VirtualMachine[2]
		};

		g_origSaveGame = reinterpret_cast<SaveGame_t>(
			vtbl.write_vfunc(0x01, reinterpret_cast<std::uintptr_t>(&DetourSaveGame))
		);

		if (!g_origSaveGame) {
			logger::error("AsyncVMSerializer: vtable write_vfunc returned null");
			return;
		}

		// Capture Fallout4.exe's TLS index from its PE TLS directory.
		// At runtime, AddressOfIndex points at the ULONG slot that holds the
		// loader-assigned TLS index for this module.
		auto hMod = GetModuleHandleW(nullptr);
		if (hMod) {
			auto* base   = reinterpret_cast<std::uint8_t*>(hMod);
			auto* dos    = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
			auto* nt     = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
			auto& tlsDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
			if (tlsDir.VirtualAddress) {
				auto* tls = reinterpret_cast<IMAGE_TLS_DIRECTORY*>(base + tlsDir.VirtualAddress);
				g_engineTlsIndex    = *reinterpret_cast<ULONG*>(tls->AddressOfIndex);
				g_engineTlsResolved = true;
				logger::info("AsyncVMSerializer: Engine TLS index = {} (resolved)", g_engineTlsIndex);
			} else {
				logger::warn("AsyncVMSerializer: Fallout4.exe has no TLS directory");
			}
		}

		g_bgWorker.Start();

		InstallPreSaveTimer();

		g_installed.store(true);
		logger::info(
			"AsyncVMSerializer: Installed (IVMSaveLoadInterface::SaveGame vtable hook, "
			"vtable=0x{:X}, orig={:p})",
			vtbl.address(), reinterpret_cast<void*>(g_origSaveGame));
	}

	void AsyncVMSerializer::Uninstall()
	{
		// Vtable patches outlive the plugin; nothing to undo.
		g_bgWorker.Stop();
		if (g_bgStorage) {
			g_bgStorage->Destroy();
			g_bgStorage.reset();
		}
		g_installed.store(false);
	}

	void AsyncVMSerializer::OnPreSave()
	{
		const bool verbose = Settings::Profiling::verboseLogging;
		if (verbose) logger::info("[diag] OnPreSave: entry (tid={})", GetCurrentThreadId());

		// Reset per-save metrics so OnPostSave can detect what actually ran.
		g_metrics.lastBgRan       = false;
		g_metrics.lastBgWorkMs    = 0.0;
		g_metrics.lastBgWaitMs    = 0.0;
		g_metrics.lastSpliceMs    = 0.0;
		g_metrics.lastBgBytes     = 0;

		if (!g_installed.load() || !Settings::Seamless::enable) {
			if (verbose) {
				logger::info("[diag] OnPreSave: skip (installed={}, enable={})",
					g_installed.load(), Settings::Seamless::enable);
			}
			return;
		}

		// Never run a bg VM save without the formID race guard live — concurrent
		// AddFormID with the main thread corrupts the save. If the lock isn't
		// active, fall back to the engine's synchronous save.
		if (!FormIDMapLock::IsActive()) {
			logger::warn("AsyncVMSerializer: FormIDMapLock inactive — bg VM save "
				"skipped this session (synchronous fallback)");
			return;
		}

		// Drain any leftover state from a prior abnormal save. The storage
		// itself is persistent — it's reset for reuse below.
		if (g_active.load()) {
			logger::warn("[diag] OnPreSave: already-active — draining");
			if (g_bgFuture.valid()) {
				try { g_bgFuture.wait(); } catch (...) {}
			}
			g_active.store(false);
		}

		// Use the IVMSaveLoadInterface captured by a prior DetourSaveGame call.
		// First save of a session is always pass-through; subsequent saves get
		// bg-thread overlap. Avoids RE::GameVM::GetSingleton() entirely so we're
		// immune to address-library ID gaps across runtimes (notably AE 1.11.191).
		void* cachedIface = g_cachedSaveLoadIface.load(std::memory_order_acquire);
		if (!cachedIface) {
			if (verbose) {
				logger::info("[diag] OnPreSave: no cached saveLoadInterface yet "
					"(first save) — will pass through and capture");
			}
			return;
		}
		if (verbose) {
			logger::info("[diag] OnPreSave: cached saveLoadInterface={:p}", cachedIface);
		}

		// Persistent bg storage: allocate once, reuse across saves. Avoids a
		// 64MB malloc/free plus first-touch page-fault warmup on every save —
		// after save 1 the buffer's hot pages stay committed.
		if (!g_bgStorage) {
			const auto bufBytes =
				static_cast<std::size_t>(Settings::Seamless::vmBufferSizeMB) * 1024 * 1024;
			g_bgStorage = std::make_shared<MallocBSStorage>();
			g_bgStorage->Init(bufBytes);
			if (verbose) {
				logger::info("[diag] OnPreSave: bg storage allocated ({} MB)", bufBytes >> 20);
			}
		} else {
			g_bgStorage->size      = 0;
			g_bgStorage->position  = 0;
			g_bgStorage->streamBuf = nullptr;
			g_bgStorage->flags18   = 0;
		}

		// Synthesize a SaveFileHandleReaderWriter — just an 8-byte object whose
		// vtable pointer points at the engine's vtable.  This mirrors the
		// Seamless Saving SKSE technique, which works because IHandleReaderWriter
		// implementations are pure-virtual dispatch with no instance state used
		// during VM serialization.
		REL::Relocation<std::uintptr_t> handlerVtbl{
			RE::VTABLE::GameScript__SaveFileHandleReaderWriter[0]
		};
		static std::uintptr_t s_handlerStub = 0;
		s_handlerStub = handlerVtbl.address();
		if (verbose) logger::info("[diag] OnPreSave: handler vtable=0x{:X}", s_handlerStub);

		auto* saveLoadInterface = cachedIface;
		auto* bgStorage         = g_bgStorage.get();
		const auto* handler     = reinterpret_cast<const void*>(&s_handlerStub);

		// Optionally capture main-thread engine TLS slot. Disabled by default
		// because the bg thread's loader-allocated fresh TLS is sufficient and
		// redirecting causes a main↔bg race on AE (1.11.191).
		if (Settings::Seamless::tlsRedirect && g_engineTlsResolved) {
			auto** mainTlsArray = reinterpret_cast<void**>(__readgsqword(0x58));
			g_mainThreadTlsSlot     = mainTlsArray[g_engineTlsIndex];
			g_mainThreadTlsCaptured = true;
			if (verbose) {
				logger::info("[diag] OnPreSave: captured main-thread TLS slot[{}]={:p}",
					g_engineTlsIndex, g_mainThreadTlsSlot);
			}
		}

		g_active.store(true);
		g_bgFuture = g_bgWorker.Submit(
			[saveLoadInterface, bgStorage, handler, verbose]() -> bool {
				if (verbose) logger::info("[diag] bg-thread: started (tid={})", GetCurrentThreadId());

				// TLS redirect: make this thread's engine-TLS slot point at the
				// main thread's data so engine code that reads __declspec(thread)
				// state sees the correct values (current scrap heap, current
				// papyrus stack, etc).  Without this, the bg thread reads a
				// zero/uninit TLS slot and either crashes or spinwaits.
				void** bgTlsArray = nullptr;
				void*  origBgSlot = nullptr;
				if (g_engineTlsResolved && g_mainThreadTlsCaptured) {
					bgTlsArray = reinterpret_cast<void**>(__readgsqword(0x58));
					origBgSlot = bgTlsArray[g_engineTlsIndex];
					bgTlsArray[g_engineTlsIndex] = g_mainThreadTlsSlot;
					if (verbose) {
						logger::info("[diag] bg-thread: TLS redirected (slot[{}]: {:p} -> {:p})",
							g_engineTlsIndex, origBgSlot, g_mainThreadTlsSlot);
					}
				} else if (verbose) {
					logger::info("[diag] bg-thread: TLS redirect skipped (resolved={}, captured={})",
						g_engineTlsResolved, g_mainThreadTlsCaptured);
				}

				const auto t0 = std::chrono::steady_clock::now();
				bool ok = false;
				try {
					ok = g_origSaveGame(saveLoadInterface, bgStorage, handler, false);
				} catch (...) {
					const auto exMs = std::chrono::duration<double, std::milli>(
						std::chrono::steady_clock::now() - t0).count();
					logger::error("[bg] EXCEPTION at {:.2f}ms (bytes_so_far={})",
						exMs, bgStorage->size);
					ok = false;
				}

				// Restore original TLS slot before thread exit.
				if (bgTlsArray) {
					bgTlsArray[g_engineTlsIndex] = origBgSlot;
				}

				const auto elapsed = std::chrono::steady_clock::now() - t0;
				g_metrics.lastBgWorkMs =
					std::chrono::duration<double, std::milli>(elapsed).count();
				if (Settings::showStats) {
					logger::info("[bg] exit work={:.2f}ms ok={} bytes={}",
						g_metrics.lastBgWorkMs, ok, bgStorage->size);
				}
				return ok;
			});
		if (verbose) logger::info("[diag] OnPreSave: bg future spawned, returning to engine");
	}

	void AsyncVMSerializer::OnPostSave()
	{
		if (!g_active.exchange(false)) return;

		// If main thread never reached SaveGame for some reason, drain.
		// Storage is persistent — reset for reuse at the next OnPreSave.
		if (g_bgFuture.valid()) {
			try { g_bgFuture.wait(); } catch (...) {}
		}
	}

	bool AsyncVMSerializer::DetourSaveGame(
		void* thiz, void* storage, const void* handler, bool flag)
	{
		const bool verbose = Settings::Profiling::verboseLogging;
		if (verbose) {
			logger::info("[diag] Detour: entry (tid={}, active={}, flag={})",
				GetCurrentThreadId(), g_active.load(), flag);
		}

		// Cache the saveLoadInterface (= thiz) the first time we see it on the
		// main save thread. OnPreSave reads this on later saves to dispatch the
		// bg thread without consulting GameVM::GetSingleton().
		if (!g_cachedSaveLoadIface.load(std::memory_order_relaxed)) {
			g_cachedSaveLoadIface.store(thiz, std::memory_order_release);
			if (verbose) {
				logger::info("[diag] Detour: cached saveLoadInterface={:p}", thiz);
			}
		}

		if (!g_active.load() || !g_bgFuture.valid()) {
			if (verbose) logger::info("[diag] Detour: pass-through to original");
			g_metrics.lastBgRan = false;
			return g_origSaveGame(thiz, storage, handler, flag);
		}

		// Wait for bg thread to finish VM serialization.
		if (verbose) logger::info("[diag] Detour: waiting on bg future...");
		const auto t0 = std::chrono::steady_clock::now();
		bool bgOk = false;
		try { bgOk = g_bgFuture.get(); } catch (...) { bgOk = false; }
		const auto waitElapsed = std::chrono::steady_clock::now() - t0;
		g_metrics.lastBgWaitMs =
			std::chrono::duration<double, std::milli>(waitElapsed).count();
		if (verbose) {
			logger::info("[diag] Detour: bg future returned (ok={}, wait={:.2f}ms)",
				bgOk, g_metrics.lastBgWaitMs);
		}

		if (!bgOk || !g_bgStorage || g_bgStorage->size == 0) {
			logger::warn("AsyncVMSerializer: bg serialization failed/empty, falling back");
			g_active.store(false);
			return g_origSaveGame(thiz, storage, handler, flag);
		}

		// ── Byte-equivalence verification (opt-in) ───────────────────────────
		// Run engine SaveGame on a scratch storage and memcmp vs bg buffer.
		// Caveats:
		//   - Doubles save time when enabled.
		//   - Engine state mutations from the first SaveGame may cause spurious
		//     diffs on the second call (e.g. RNG advance, time progression).
		//     A clean MATCH still confirms format equivalence; a DIFF needs
		//     contextual interpretation.
		if (Settings::Profiling::verifyBgBytes) {
			auto vs = std::make_shared<MallocBSStorage>();
			vs->Init(static_cast<std::size_t>(Settings::Seamless::vmBufferSizeMB) * 1024 * 1024);

			const auto vt0 = std::chrono::steady_clock::now();
			bool vok = false;
			try { vok = g_origSaveGame(thiz, vs.get(), handler, flag); }
			catch (...) { vok = false; }
			const auto vMs = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - vt0).count();

			if (!vok) {
				logger::warn("[verify] engine SaveGame returned false (work={:.2f}ms, bytes={})",
					vMs, vs->size);
			} else if (vs->size != g_bgStorage->size) {
				logger::warn("[verify] SIZE MISMATCH bg={} verify={} (work={:.2f}ms)",
					g_bgStorage->size, vs->size, vMs);
			} else {
				const auto* a = reinterpret_cast<const std::uint8_t*>(g_bgStorage->buffer);
				const auto* b = reinterpret_cast<const std::uint8_t*>(vs->buffer);
				const auto N = vs->size;
				if (std::memcmp(a, b, N) == 0) {
					logger::info("[verify] MATCH {} bytes byte-identical (work={:.2f}ms)",
						N, vMs);
				} else {
					std::size_t diff = 0;
					while (diff < N && a[diff] == b[diff]) ++diff;
					std::size_t diffCount = 0;
					for (std::size_t i = diff; i < N; ++i) {
						if (a[i] != b[i]) ++diffCount;
					}
					logger::warn(
						"[verify] BYTE DIFF first@{} bg=0x{:02X} vs=0x{:02X}, total_diffs={}/{} ({:.3f}%) work={:.2f}ms",
						diff, a[diff], b[diff], diffCount, N,
						(100.0 * diffCount) / static_cast<double>(N), vMs);
				}
			}
			vs->Destroy();
		}

		const auto spliceT0 = std::chrono::steady_clock::now();
		const bool ok = SpliceIntoRealStorage(storage, *g_bgStorage);
		const auto spliceElapsed = std::chrono::steady_clock::now() - spliceT0;
		g_metrics.lastSpliceMs =
			std::chrono::duration<double, std::milli>(spliceElapsed).count();

		g_metrics.totalSplices.fetch_add(1);
		g_metrics.bytesPushed.fetch_add(g_bgStorage->size);
		g_metrics.lastBgBytes = g_bgStorage->size;
		g_metrics.lastBgRan = true;

		if (Settings::Profiling::verboseLogging) {
			logger::info(
				"[diag] Detour: spliced {} bytes (bg-work={:.2f}ms, bg-wait={:.2f}ms, splice={:.2f}ms)",
				g_bgStorage->size, g_metrics.lastBgWorkMs, g_metrics.lastBgWaitMs,
				g_metrics.lastSpliceMs);
		}

		g_active.store(false);
		return ok;
	}

	// ── PreSave timing hook ────────────────────────────────────────────────────
	//
	// Measures the engine's per-save VM preparation (full GC, save-handle
	// assignment walks, writable string/type table rebuild). Pure timing —
	// behavior is unchanged. Used to decide whether a Seamless-style
	// ResetState replacement is worth porting: F4's PreSave already builds the
	// type table from attached scripts only (the main Skyrim ResetState win),
	// so the remaining candidates are the GC and the table rebuild.

	void AsyncVMSerializer::DetourPreSave(void* vm)
	{
		const auto t0 = std::chrono::steady_clock::now();
		g_origPreSave(vm);
		g_metrics.lastPreSaveMs = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - t0).count();
	}

	void AsyncVMSerializer::DetourForceGC(void* vm)
	{
		const auto t0 = std::chrono::steady_clock::now();
		g_origForceGC(vm);
		g_metrics.lastGCMs = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - t0).count();
	}

	void AsyncVMSerializer::InstallPreSaveTimer()
	{
		// Measurement scaffolding only — in production (stats off) these hooks
		// are never installed, keeping the hook count minimal.
		if (!Settings::showStats) return;

		// Per-runtime offsets. Only OG is mapped so far; other runtimes simply
		// skip the timers (metrics stay 0).
		std::uintptr_t presaveOff = 0;
		std::uintptr_t gcOff = 0;
		if (!REL::Module::IsVR() && REL::Module::get().version() == REL::Version{ 1, 10, 163, 0 }) {
			presaveOff = 0x2743ea0;  // OG BSScript::Internal::VirtualMachine::PreSave
			gcOff      = 0x2741600;  // OG BSScript::Internal::VirtualMachine::ForceFullGarbageCollection
		}
		if (!presaveOff) {
			logger::info("AsyncVMSerializer: PreSave timer skipped (no offset for this runtime)");
			return;
		}

		const auto initStatus = MH_Initialize();
		if (initStatus != MH_OK && initStatus != MH_ERROR_ALREADY_INITIALIZED) return;

		auto timerHook = [](std::uintptr_t off, void* detour, void** orig, const char* name) {
			const auto target = REL::Module::get().base() + off;
			if (MH_CreateHook(reinterpret_cast<void*>(target), detour, orig) != MH_OK ||
				MH_EnableHook(reinterpret_cast<void*>(target)) != MH_OK) {
				logger::warn("AsyncVMSerializer: {} timer hook failed", name);
				return;
			}
			logger::info("AsyncVMSerializer: {} timer installed @ 0x{:X}", name, target);
		};
		timerHook(presaveOff, reinterpret_cast<void*>(&DetourPreSave),
			reinterpret_cast<void**>(&g_origPreSave), "PreSave");
		timerHook(gcOff, reinterpret_cast<void*>(&DetourForceGC),
			reinterpret_cast<void**>(&g_origForceGC), "ForceGC");
	}

	bool AsyncVMSerializer::SpliceIntoRealStorage(void* realStorage, MallocBSStorage& bgStorage)
	{
		auto* base = static_cast<std::uint8_t*>(realStorage);
		const bool prevFlag = *reinterpret_cast<bool*>(base + 0x18);
		*reinterpret_cast<bool*>(base + 0x18) = false;

		using Write_t = std::uint32_t (*)(void* thiz, std::size_t numBytes, const std::byte* bytes);
		auto** vtbl   = *reinterpret_cast<void***>(realStorage);
		auto write    = reinterpret_cast<Write_t>(vtbl[5]);
		const auto err = write(realStorage, bgStorage.size, bgStorage.buffer);

		*reinterpret_cast<bool*>(base + 0x18) = prevFlag;
		return err == 0;
	}

	const AsyncVMSerializer::Metrics& AsyncVMSerializer::GetMetrics()
	{
		return g_metrics;
	}
}
