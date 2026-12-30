#include "PCH.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include "VirtualBuffer.h"

namespace FastSave
{
	VirtualBuffer::VirtualBuffer(size_t reserveBytes)
		: reservedSize_(reserveBytes)
	{
		base_ = static_cast<uint8_t*>(
			VirtualAlloc(nullptr, reserveBytes, MEM_RESERVE, PAGE_NOACCESS));

		if (!base_) {
			logger::error("VirtualBuffer: Failed to reserve {} MB",
				reserveBytes / (1024 * 1024));
			reservedSize_ = 0;
			return;
		}

		// Pre-commit the first INITIAL_COMMIT bytes (or the entire reservation,
		// whichever is smaller). VEH-driven lazy commits cost ~10-50µs per page
		// fault on Windows; pre-committing the typical-save working set up front
		// avoids dozens of those round-trips on the hot save path.
		size_t initialCommit = INITIAL_COMMIT;
		if (initialCommit > reserveBytes) initialCommit = reserveBytes;
		if (VirtualAlloc(base_, initialCommit, MEM_COMMIT, PAGE_READWRITE)) {
			committedSize_ = initialCommit;
		} else if (VirtualAlloc(base_, COMMIT_GRANULARITY, MEM_COMMIT, PAGE_READWRITE)) {
			// Fall back to a single granule if the bigger commit fails (low memory).
			committedSize_ = COMMIT_GRANULARITY;
		}

		logger::debug("VirtualBuffer: Reserved {} MB, pre-committed {} MB at {:p}",
			reserveBytes / (1024 * 1024),
			committedSize_ / (1024 * 1024),
			static_cast<void*>(base_));
	}

	VirtualBuffer::~VirtualBuffer()
	{
		if (base_) {
			VirtualFree(base_, 0, MEM_RELEASE);
			base_ = nullptr;
		}
	}

	VirtualBuffer::VirtualBuffer(VirtualBuffer&& o) noexcept
		: base_(o.base_), reservedSize_(o.reservedSize_),
		  committedSize_(o.committedSize_), size_(o.size_)
	{
		o.base_ = nullptr;
		o.reservedSize_ = o.committedSize_ = o.size_ = 0;
	}

	VirtualBuffer& VirtualBuffer::operator=(VirtualBuffer&& o) noexcept
	{
		if (this != &o) {
			if (base_) VirtualFree(base_, 0, MEM_RELEASE);
			base_ = o.base_;
			reservedSize_ = o.reservedSize_;
			committedSize_ = o.committedSize_;
			size_ = o.size_;
			o.base_ = nullptr;
			o.reservedSize_ = o.committedSize_ = o.size_ = 0;
		}
		return *this;
	}

	bool VirtualBuffer::Write(const void* data, size_t count)
	{
		return WriteAt(size_, data, count);
	}

	bool VirtualBuffer::WriteAt(size_t offset, const void* data, size_t count)
	{
		if (!base_ || !data || count == 0) return false;

		// Overflow-safe range check: avoid (offset + count) wrapping on huge inputs.
		if (count > reservedSize_ || offset > reservedSize_ - count) {
			logger::error("VirtualBuffer: Write at offset {} + {} exceeds reserved size {}",
				offset, count, reservedSize_);
			return false;
		}
		const size_t end = offset + count;

		if (!EnsureCommitted(end)) return false;

		memcpy(base_ + offset, data, count);

		if (end > size_)
			size_ = end;

		return true;
	}

	bool VirtualBuffer::Read(void* dest, size_t offset, size_t count) const
	{
		if (!base_ || !dest) return false;
		// Overflow-safe range check.
		if (count > size_ || offset > size_ - count) return false;
		memcpy(dest, base_ + offset, count);
		return true;
	}

	bool VirtualBuffer::EnsureCommitted(size_t neededBytes)
	{
		if (neededBytes <= committedSize_) return true;

		// Round up to commit granularity
		size_t target = (neededBytes + COMMIT_GRANULARITY - 1) & ~(COMMIT_GRANULARITY - 1);
		if (target > reservedSize_) target = reservedSize_;

		void* result = VirtualAlloc(
			base_ + committedSize_,
			target - committedSize_,
			MEM_COMMIT,
			PAGE_READWRITE);

		if (!result) {
			logger::error("VirtualBuffer: Failed to commit {} -> {} bytes",
				committedSize_, target);
			return false;
		}

		committedSize_ = target;
		return true;
	}

	void VirtualBuffer::Reset(bool decommit)
	{
		size_ = 0;

		// Decommit pages beyond INITIAL_COMMIT — keep the pre-committed working
		// set hot for the next save instead of forcing every save to re-fault
		// the same first 4 MB.
		if (decommit && base_ && committedSize_ > INITIAL_COMMIT) {
			VirtualFree(base_ + INITIAL_COMMIT,
				committedSize_ - INITIAL_COMMIT, MEM_DECOMMIT);
			committedSize_ = INITIAL_COMMIT;
		}
	}

	bool VirtualBuffer::Contains(const void* addr) const
	{
		auto p = static_cast<const uint8_t*>(addr);
		return p >= base_ && p < base_ + reservedSize_;
	}

	bool VirtualBuffer::HandlePageFault(void* faultAddr)
	{
		if (!Contains(faultAddr)) return false;

		auto offset = static_cast<size_t>(static_cast<uint8_t*>(faultAddr) - base_);
		size_t pageStart = offset & ~(COMMIT_GRANULARITY - 1);

		if (pageStart < committedSize_) return false;  // already committed

		void* result = VirtualAlloc(
			base_ + pageStart, COMMIT_GRANULARITY,
			MEM_COMMIT, PAGE_READWRITE);

		if (result) {
			if (pageStart + COMMIT_GRANULARITY > committedSize_)
				committedSize_ = pageStart + COMMIT_GRANULARITY;
			return true;
		}

		return false;
	}

}  // namespace FastSave
