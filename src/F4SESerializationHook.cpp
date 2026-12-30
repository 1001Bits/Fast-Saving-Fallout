#include "PCH.h"
#include "F4SESerializationHook.h"
#include "VirtualBuffer.h"
#include "Settings.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace FastSave
{
	// ── F4SE Interface Resolution ───────────────────────────────────────────
	//
	// CommonLibF4's F4SE::GetSerializationInterface() returns a pointer to F4SE's
	// real F4SESerializationInterface struct (the wrapper class is reinterpret_cast
	// from the same memory).  We use it directly instead of pattern-scanning the
	// F4SE binary — the prior heuristic scan ("version=1 followed by 12 in-text
	// pointers") could in theory match an unrelated structure in a future F4SE
	// release and silently corrupt cosaves.
	//
	// Struct layout (must match detail::F4SESerializationInterface):
	//   +0x00: version (uint32 = 1)
	//   +0x08..0x30: setup callbacks (SetUniqueID, SetRevert/Save/Load/Delete, WriteRecord)
	//   +0x38: OpenRecord
	//   +0x40: WriteRecordData
	//   +0x48: GetNextRecordInfo
	//   +0x50: ReadRecordData
	//   +0x58: ResolveHandle
	//   +0x60: ResolveFormID

	uintptr_t F4SESerializationHook::FindSerializationInterface()
	{
		const auto* iface = F4SE::GetSerializationInterface();
		if (!iface) {
			logger::error("F4SESerializationHook: F4SE::GetSerializationInterface() returned null");
			return 0;
		}

		const auto addr = reinterpret_cast<uintptr_t>(iface);

		// Sanity check: the version field at +0 must be 1 (kVersion), and the
		// four slots we patch must be distinct in-memory function pointers.
		// If any of these fail we refuse to patch — better a missing speedup
		// than a corrupted cosave.
		if (iface->Version() != 1) {
			logger::error("F4SESerializationHook: Unexpected interface version {}", iface->Version());
			return 0;
		}

		const auto* slots = reinterpret_cast<const uintptr_t*>(addr);
		// slots[0]=version+padding, slots[1..6]=setup, slots[7]=OpenRecord,
		// slots[8]=WriteRecordData, slots[9]=GetNextRecordInfo, slots[10]=ReadRecordData
		const uintptr_t openRec  = slots[7];
		const uintptr_t writeRec = slots[8];
		const uintptr_t getNext  = slots[9];
		const uintptr_t readRec  = slots[10];

		if (!openRec || !writeRec || !getNext || !readRec ||
			openRec == writeRec || getNext == readRec) {
			logger::error("F4SESerializationHook: Interface slots look bogus "
				"(open={:p} write={:p} getnext={:p} read={:p}) — refusing to patch",
				(void*)openRec, (void*)writeRec, (void*)getNext, (void*)readRec);
			return 0;
		}

		logger::info("F4SESerializationHook: Resolved interface at 0x{:X} (v{})",
			addr, iface->Version());
		return addr;
	}

	// ── Install / Uninstall ─────────────────────────────────────────────────

	bool F4SESerializationHook::Install()
	{
		if (g_installed.load()) return true;
		if (!Settings::IOAccel::accelerateCosaves) {
			logger::info("F4SESerializationHook: Disabled (cosave acceleration off)");
			return true;
		}

		// LAYER 1 DISABLED — the API-level hook strategy doesn't work for F4SE.
		// F4SE's WriteRecordData (Serialization.cpp:222) calls s_currentFile.WriteBuf
		// directly to disk; it isn't a "submit to F4SE then F4SE flushes later"
		// flow. Intercepting OpenRecord/WriteRecordData absorbed plugin record
		// data into our local buffer with no path to write it back, so .f4se
		// ended up as a 20-byte header stub instead of the real cosave content.
		//
		// Cosave acceleration now flows through Layer 2 (SaveIOAccelerator),
		// which buffers .f4se WriteFile calls at the Win32 level — same approach
		// that worked for .fos.tmp. SaveIOAccelerator's IsActive() check sees
		// g_installed=false here and picks up .f4se files automatically.
		logger::debug("F4SESerializationHook: Skipped (cosave I/O routed through SaveIOAccelerator)");
		return true;
	}

	void F4SESerializationHook::Uninstall()
	{
		if (!g_installed.load()) return;

		if (g_f4seWriteRecordDataSlot)
			*reinterpret_cast<uintptr_t*>(g_f4seWriteRecordDataSlot) = reinterpret_cast<uintptr_t>(origWriteRecordData);
		if (g_f4seOpenRecordSlot)
			*reinterpret_cast<uintptr_t*>(g_f4seOpenRecordSlot) = reinterpret_cast<uintptr_t>(origOpenRecord);
		if (g_f4seGetNextRecordInfoSlot)
			*reinterpret_cast<uintptr_t*>(g_f4seGetNextRecordInfoSlot) = reinterpret_cast<uintptr_t>(origGetNextRecordInfo);
		if (g_f4seReadRecordDataSlot)
			*reinterpret_cast<uintptr_t*>(g_f4seReadRecordDataSlot) = reinterpret_cast<uintptr_t>(origReadRecordData);

		g_installed.store(false);
		g_saveBuffer.reset();
		g_loadBuffer.reset();
		logger::info("F4SESerializationHook: Uninstalled");
	}

	bool F4SESerializationHook::IsActive()
	{
		return g_installed.load() && Settings::IOAccel::accelerateCosaves;
	}

	const F4SESerializationHook::Metrics& F4SESerializationHook::GetMetrics()
	{
		return g_metrics;
	}

	// ── Save Activation ──────────────────────────────────────────────────────

	void F4SESerializationHook::OnSaveBegin()
	{
		if (!g_saveBuffer) return;  // install failed; OnSaveBegin is a no-op
		g_savingActive.store(true);
		std::lock_guard lock(g_saveMutex);
		g_saveBuffer->Reset();
		g_chunkOpen.store(false);
		g_metrics.totalRecordsWritten = 0;
		g_metrics.totalBytesBuffered = 0;
		g_metrics.totalPluginsSaved = 0;
	}

	void F4SESerializationHook::OnSaveEnd()
	{
		g_savingActive.store(false);
	}

	void F4SESerializationHook::OnLoadBegin()
	{
		if (!g_loadBuffer) return;
		g_loadingActive.store(true);
		g_loadPosition.store(0);
		g_loadChunkOpen.store(false);
		g_loadChunkRemaining.store(0);
	}

	void F4SESerializationHook::OnLoadEnd()
	{
		g_loadingActive.store(false);
	}

	// ── Detour: OpenRecord ───────────────────────────────────────────────────
	// Called when a plugin starts a new record chunk.
	// We write a header to our buffer: type(4) + version(4) + length_placeholder(4)
	// The length is filled in when the next OpenRecord or save-end fires.

	bool __cdecl F4SESerializationHook::DetourOpenRecord(uint32_t type, uint32_t version)
	{
		// Flush the previous chunk if one is open
		if (g_chunkOpen.load()) {
			// The chunk length was written incrementally via WriteRecordData,
			// so we just need to update the header with the final length.
			g_chunkOpen.store(false);
			g_metrics.totalRecordsWritten++;
			g_metrics.totalPluginsSaved++;
		}

		// Write new chunk header: type, version, length (placeholder)
		std::lock_guard lock(g_saveMutex);

		uint32_t header[3] = { type, version, 0 };
		if (!g_saveBuffer->Write(header, sizeof(header))) {
			logger::error("F4SESerializationHook: OpenRecord buffer overflow (type=0x{:X})", type);
			return false;
		}

		g_currentRecordType.store(type);
		g_currentRecordVersion.store(version);
		g_currentRecordLength.store(0);
		g_chunkOpen.store(true);

		if (Settings::Profiling::verboseLogging) {
			logger::info("F4SESerializationHook: OpenRecord type=0x{:X} version={}", type, version);
		}
		return true;
	}

	// ── Detour: WriteRecordData ──────────────────────────────────────────────

	bool __cdecl F4SESerializationHook::DetourWriteRecordData(const void* buf, uint32_t length)
	{
		if (!buf || length == 0) return true;

		if (!g_chunkOpen.load()) {
			// F4SE allows WriteRecordData without OpenRecord (rare but possible)
			// Fall back to original
			return origWriteRecordData(buf, length);
		}

		std::lock_guard lock(g_saveMutex);

		if (!g_saveBuffer->Write(buf, length)) {
			logger::error("F4SESerializationHook: WriteRecordData buffer overflow ({} bytes)", length);
			return false;
		}

		g_currentRecordLength.fetch_add(length);
		g_metrics.totalBytesBuffered += length;
		g_metrics.totalWriteFileCallsSaved++;  // this would have been a WriteFile call

		return true;
	}

	// ── Detour: GetNextRecordInfo (load path) ───────────────────────────────

	bool __cdecl F4SESerializationHook::DetourGetNextRecordInfo(uint32_t* type, uint32_t* version, uint32_t* length)
	{
		if (!g_loadingActive.load()) {
			return origGetNextRecordInfo(type, version, length);
		}

		// Flush previous chunk if open
		if (g_loadChunkOpen.load() && g_loadChunkRemaining.load() > 0) {
			logger::warn("F4SESerializationHook: Plugin didn't finish reading chunk ({} bytes remaining)",
				g_loadChunkRemaining.load());
		}

		std::lock_guard lock(g_loadMutex);

		auto& buf = *g_loadBuffer;
		auto pos = g_loadPosition.load();

		if (pos + 12 > buf.Size()) return false;  // no more data

		uint32_t header[3];
		buf.Read(header, pos, sizeof(header));

		*type = header[0];
		*version = header[1];
		*length = header[2];

		g_loadPosition.fetch_add(12);
		g_loadChunkType.store(header[0]);
		g_loadChunkVersion.store(header[1]);
		g_loadChunkRemaining.store(header[2]);
		g_loadChunkOpen.store(true);

		if (Settings::Profiling::verboseLogging) {
			logger::info("F4SESerializationHook: GetNextRecordInfo type=0x{:X} version={} length={}",
				header[0], header[1], header[2]);
		}
		return true;
	}

	// ── Detour: ReadRecordData (load path) ──────────────────────────────────

	uint32_t __cdecl F4SESerializationHook::DetourReadRecordData(void* buf, uint32_t length)
	{
		if (!g_loadingActive.load()) {
			return origReadRecordData(buf, length);
		}

		if (!g_loadChunkOpen.load()) {
			return origReadRecordData(buf, length);
		}

		std::lock_guard lock(g_loadMutex);

		auto remaining = g_loadChunkRemaining.load();
		auto toRead = (length < remaining) ? length : remaining;

		if (toRead == 0) return 0;

		auto& loadBuf = *g_loadBuffer;
		auto pos = g_loadPosition.load();

		if (!loadBuf.Read(buf, pos, toRead)) {
			return origReadRecordData(buf, length);  // fallback
		}

		g_loadPosition.fetch_add(toRead);
		g_loadChunkRemaining.fetch_sub(toRead);

		return toRead;
	}

}  // namespace FastSave
