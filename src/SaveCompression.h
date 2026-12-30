#pragma once

#include <cstdint>

namespace FastSave
{
	// ── SaveCompression (Starfield-lessons Phase 2A, corrected for F4) ─────────
	//
	// F4 already zlib-compresses every changed form individually during save:
	// BGSSaveFormBuffer::Save → BGSSaveLoadUtilities::CompressBuffer, which per
	// call does deflateInit_ + deflate(Z_FINISH) + deflateEnd AND a 268KB
	// scrap-heap workspace alloc/free. Thousands of calls per save, all on the
	// main thread's form-save path.
	//
	// This hook replaces CompressBuffer with libdeflate's single-shot zlib
	// compressor (level 6 ≈ engine's Z_DEFAULT_COMPRESSION ratio, 3-6× faster,
	// thread-local compressor reused across calls — no workspace churn).
	//
	// Output is standard zlib-container data: saves remain 100% loadable by a
	// vanilla game without this mod. The compressed BYTES differ from what
	// zlib would emit (different encoder choices, same format); the
	// decompressed content is identical, which safety mode verifies per call
	// via a round-trip decompress + memcmp.
	//
	// Engine semantics preserved exactly:
	//   - srcLen < 0x20            → return 0 (caller stores raw)
	//   - output doesn't fit in
	//     min(dstCap, srcLen-1)    → return 0 (caller stores raw)
	//   - success                  → return compressed byte count

	class SaveCompression
	{
	public:
		static void Install();

		struct Metrics
		{
			std::uint64_t calls{ 0 };
			std::uint64_t bytesIn{ 0 };
			std::uint64_t bytesOut{ 0 };
			double        totalMs{ 0.0 };
		};
		static Metrics GetMetrics();
		static void    ResetMetrics();

	private:
		static std::uintptr_t ResolveAddress();

		// Engine: int BGSSaveLoadUtilities::CompressBuffer(
		//             const void* src, uint32 srcLen, void* dst, uint32 dstCap)
		using CompressBuffer_t = int (*)(const void* src, std::uint32_t srcLen,
		                                 void* dst, std::uint32_t dstCap);
		static int DetourCompressBuffer(const void* src, std::uint32_t srcLen,
		                                void* dst, std::uint32_t dstCap);

		static inline CompressBuffer_t g_origCompressBuffer{ nullptr };
		static inline std::atomic<bool> g_installed{ false };
	};
}
