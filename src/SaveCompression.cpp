#include "PCH.h"
#include "SaveCompression.h"
#include "Settings.h"

#include <MinHook.h>
#include <libdeflate.h>

namespace FastSave
{
	namespace
	{
		// Engine uses Z_DEFAULT_COMPRESSION (level 6). libdeflate level 6
		// matches or slightly beats zlib-6's ratio at a fraction of the cost,
		// so save sizes stay ~equal to vanilla.
		constexpr int kLevel = 6;

		// Thread-local compressor, allocated once per thread and reused —
		// replaces the engine's per-call 268KB scrap workspace.
		struct CompressorDeleter
		{
			void operator()(libdeflate_compressor* c) const
			{
				if (c) libdeflate_free_compressor(c);
			}
		};
		thread_local std::unique_ptr<libdeflate_compressor, CompressorDeleter> t_compressor;

		struct DecompressorDeleter
		{
			void operator()(libdeflate_decompressor* d) const
			{
				if (d) libdeflate_free_decompressor(d);
			}
		};
		thread_local std::unique_ptr<libdeflate_decompressor, DecompressorDeleter> t_verifier;

		std::atomic<std::uint64_t> g_calls{ 0 };
		std::atomic<std::uint64_t> g_bytesIn{ 0 };
		std::atomic<std::uint64_t> g_bytesOut{ 0 };
		std::atomic<std::uint64_t> g_ns{ 0 };
	}

	std::uintptr_t SaveCompression::ResolveAddress()
	{
		// BGSSaveLoadUtilities::CompressBuffer per runtime. Exact-match;
		// unknown → 0 → engine zlib continues (no behavior change). The codec
		// swap is independent of the other layers and self-verifies in safety
		// mode, so it's safe to enable wherever the offset is confirmed.
		const auto base = REL::Module::get().base();
		const auto ver  = REL::Module::get().version();
		if (REL::Module::IsVR()) {
			return base + 0xD49C00;  // VR 1.2.72 (symbol-confirmed, semantics match OG)
		}
		if (ver == REL::Version{ 1, 11, 221, 0 }) {
			return base + 0xC0AD90;  // AE 1.11.221 (byte-sig ported from OG, verified)
		}
		if (ver == REL::Version{ 1, 11, 191, 0 }) {
			return base + 0xC0AC00;  // AE 1.11.191 (symbol-confirmed)
		}
		if (ver == REL::Version{ 1, 10, 984, 0 }) {
			return base + 0xB851C0;  // NG 1.10.984 (symbol-confirmed)
		}
		if (ver == REL::Version{ 1, 10, 980, 0 }) {
			return base + 0xB84E10;  // NG 1.10.980 (addrlib ID-mapped from 984)
		}
		if (ver == REL::Version{ 1, 10, 163, 0 }) {
			return base + 0xCFF640;  // OG 1.10.163
		}
		return 0;  // unknown
	}

	int SaveCompression::DetourCompressBuffer(
		const void* src, std::uint32_t srcLen, void* dst, std::uint32_t dstCap)
	{
		// Engine semantics: tiny buffers are stored uncompressed.
		if (srcLen < 0x20 || !src || !dst) return 0;

		// Engine clamps output space to srcLen-1: compression only counts if
		// it actually shrinks the data.
		const std::uint32_t cap = (dstCap < srcLen - 1) ? dstCap : srcLen - 1;

		if (!t_compressor) {
			t_compressor.reset(libdeflate_alloc_compressor(kLevel));
			if (!t_compressor) return g_origCompressBuffer
				? g_origCompressBuffer(src, srcLen, dst, dstCap) : 0;
		}

		const bool stats = Settings::showStats;
		const auto t0 = stats ? std::chrono::steady_clock::now()
		                      : std::chrono::steady_clock::time_point{};

		const std::size_t produced = libdeflate_zlib_compress(
			t_compressor.get(), src, srcLen, dst, cap);

		if (stats) {
			g_ns.fetch_add(static_cast<std::uint64_t>(
				std::chrono::duration_cast<std::chrono::nanoseconds>(
					std::chrono::steady_clock::now() - t0).count()),
				std::memory_order_relaxed);
			g_calls.fetch_add(1, std::memory_order_relaxed);
			g_bytesIn.fetch_add(srcLen, std::memory_order_relaxed);
			g_bytesOut.fetch_add(produced, std::memory_order_relaxed);
		}

		// Safety mode: round-trip our output and require byte-identical input.
		// Catches any codec disagreement at save time instead of at load.
		if (produced > 0 && Settings::safetyChecks) {
			if (!t_verifier) t_verifier.reset(libdeflate_alloc_decompressor());
			static thread_local std::vector<std::uint8_t> rt;
			rt.resize(srcLen);
			std::size_t actual = 0;
			const auto r = libdeflate_zlib_decompress(
				t_verifier.get(), dst, produced, rt.data(), srcLen, &actual);
			if (r != LIBDEFLATE_SUCCESS || actual != srcLen ||
				std::memcmp(rt.data(), src, srcLen) != 0) {
				logger::error(
					"[compress-verify] ROUND-TRIP MISMATCH (in={} out={} rt={} r={}) — "
					"falling back to engine zlib for this buffer",
					srcLen, produced, actual, static_cast<int>(r));
				return g_origCompressBuffer
					? g_origCompressBuffer(src, srcLen, dst, dstCap) : 0;
			}
		}

		// 0 = didn't fit under cap → caller stores the buffer uncompressed,
		// exactly as with the engine's zlib.
		return static_cast<int>(produced);
	}

	void SaveCompression::Install()
	{
		if (g_installed.load()) return;
		// No point in benchmark mode — it measures vanilla.
		if (Settings::benchmarkMode) {
			logger::info("SaveCompression: Disabled (benchmark mode)");
			return;
		}

		const auto target = ResolveAddress();
		if (!target) {
			logger::info("SaveCompression: Skipped (no CompressBuffer offset for this runtime)");
			return;
		}

		const auto initStatus = MH_Initialize();
		if (initStatus != MH_OK && initStatus != MH_ERROR_ALREADY_INITIALIZED) {
			logger::error("SaveCompression: MH_Initialize failed ({})", static_cast<int>(initStatus));
			return;
		}

		if (MH_CreateHook(reinterpret_cast<void*>(target),
				reinterpret_cast<void*>(&DetourCompressBuffer),
				reinterpret_cast<void**>(&g_origCompressBuffer)) != MH_OK ||
			MH_EnableHook(reinterpret_cast<void*>(target)) != MH_OK) {
			logger::error("SaveCompression: hook failed @ 0x{:X}", target);
			return;
		}

		g_installed.store(true);
		logger::info("SaveCompression: Installed (libdeflate level {} replacing engine zlib @ 0x{:X})",
			kLevel, target);
	}

	SaveCompression::Metrics SaveCompression::GetMetrics()
	{
		return Metrics{
			g_calls.load(std::memory_order_relaxed),
			g_bytesIn.load(std::memory_order_relaxed),
			g_bytesOut.load(std::memory_order_relaxed),
			static_cast<double>(g_ns.load(std::memory_order_relaxed)) / 1e6,
		};
	}

	void SaveCompression::ResetMetrics()
	{
		g_calls.store(0, std::memory_order_relaxed);
		g_bytesIn.store(0, std::memory_order_relaxed);
		g_bytesOut.store(0, std::memory_order_relaxed);
		g_ns.store(0, std::memory_order_relaxed);
	}
}
