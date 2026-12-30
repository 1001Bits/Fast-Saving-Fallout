#pragma once

// ── VirtualBuffer ────────────────────────────────────────────────────────────
// Pre-allocated virtual memory with lazy commit.
// Adapted from save-load-accelerator's LargeAndLowOverheadSequentialBuffer.
//
// Reserves a large region (default 256 MB) with MEM_RESERVE, then commits
// pages on demand in 64 KB granules.  Supports both sequential and random
// writes so the game's save pipeline (which may seek backward to update
// headers) works correctly.

namespace FastSave
{
	class VirtualBuffer
	{
	public:
		explicit VirtualBuffer(size_t reserveBytes = 256 * 1024 * 1024);
		~VirtualBuffer();

		VirtualBuffer(const VirtualBuffer&) = delete;
		VirtualBuffer& operator=(const VirtualBuffer&) = delete;
		VirtualBuffer(VirtualBuffer&&) noexcept;
		VirtualBuffer& operator=(VirtualBuffer&&) noexcept;

		// ── Accessors ────────────────────────────────────────────────────
		uint8_t*       Data()       { return base_; }
		const uint8_t* Data() const { return base_; }
		size_t  Size()      const { return size_; }
		size_t  Capacity()  const { return reservedSize_; }
		size_t  Committed() const { return committedSize_; }
		bool    Valid()     const { return base_ != nullptr; }

		// ── Operations ───────────────────────────────────────────────────

		// Append data at the end (advances size)
		bool Write(const void* data, size_t count);

		// Write at arbitrary offset (for seek-then-write patterns)
		bool WriteAt(size_t offset, const void* data, size_t count);

		// Read from the buffer
		bool Read(void* dest, size_t offset, size_t count) const;

		// Set logical size directly (e.g. after filling via Data() pointer)
		void SetSize(size_t newSize) { size_ = newSize; }

		// Commit enough pages to cover `neededBytes` from base
		bool EnsureCommitted(size_t neededBytes);

		// Reset for reuse.  If decommit=true, returns pages to the OS.
		void Reset(bool decommit = false);

		// Check if a pointer falls within the reserved region
		bool Contains(const void* addr) const;

		// Handle a page fault within the buffer (for VEH)
		bool HandlePageFault(void* faultAddr);

	private:
		uint8_t* base_{ nullptr };
		size_t   reservedSize_{ 0 };
		size_t   committedSize_{ 0 };
		size_t   size_{ 0 };

		static constexpr size_t COMMIT_GRANULARITY = 64 * 1024;     // 64 KB — per-fault commit
		static constexpr size_t INITIAL_COMMIT     = 4 * 1024 * 1024; // 4 MB — pre-commit at create
	};

}  // namespace FastSave
