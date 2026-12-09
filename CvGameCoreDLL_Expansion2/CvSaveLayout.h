#pragma once

#ifndef CVSAVELAYOUT_H
#define CVSAVELAYOUT_H

// Save layout log: an opt-in diagnostic for savegame differences.
//
// While the DLL writes its part of a savegame, every section of the data - the game, the map, each player and team
// (the roots), each plot, city and unit, and every member a CvStreamSaveVisitor writes - is logged with its path,
// offset, size and a hash of its bytes to Logs\SaveLayout.log. Two saves that should be equal can then be compared
// section by section (scripts\compare_save_layout.py), which names the object and the member that differ.
//
// Enable it with the environment variable VP_SAVE_LAYOUT_LOG=<depth>: sections up to <depth> levels below a root are
// logged (roots are depth 0; 99 logs everything). Unset or 0 means off; then each write costs one flag test.
//
// Log lines: path <TAB> offset <TAB> size <TAB> hash <TAB> site
//   path    root/child/..., e.g. "player[3]/#118/city[8195]/#40". "#N" is the Nth unnamed section of its parent.
//   offset  bytes from the start of the root (each root is a separate call from the exe; in a .Civ5Save the roots
//           follow each other in the decompressed data, game first)
//   hash    FNV-1a 32 of the section's bytes
//   site    for sections a visitor wrote, the call site as an offset into the DLL (resolve with llvm-symbolizer and
//           the PDB of the same build), otherwise "-"
// A section's line follows the lines of its children. Lines starting with '#' are comments.

class CvSaveLayout
{
public:
	// True while a root is being written with the log enabled.
	static bool isRecording()
	{
		return s_bRecording;
	}

	// Data written to a save stream (CvBufferedWriteStream).
	static void feed(const void* pData, unsigned int uBytes);

	// Opens a section. A root starts recording if the log is enabled; any other section only opens while recording.
	// szLabel NULL makes an unnamed "#N" section; iIndex >= 0 appends "[iIndex]" to the label.
	static bool enter(const char* szLabel, int iIndex, const void* pCallSite, bool bRoot);
	static void leave();

private:
	static bool s_bRecording;
};

// Opens a section for its lifetime.
class CvSaveLayoutScope
{
public:
	explicit CvSaveLayoutScope(const char* szLabel, int iIndex = -1, bool bRoot = false)
		: m_bOpen(CvSaveLayout::isRecording() || bRoot ? CvSaveLayout::enter(szLabel, iIndex, 0, bRoot) : false)
	{}
	~CvSaveLayoutScope()
	{
		if (m_bOpen)
			CvSaveLayout::leave();
	}

private:
	CvSaveLayoutScope(const CvSaveLayoutScope&);
	CvSaveLayoutScope& operator=(const CvSaveLayoutScope&);

	bool m_bOpen;
};

// A root section: one of the DLL's top-level save calls.
class CvSaveLayoutRoot : public CvSaveLayoutScope
{
public:
	explicit CvSaveLayoutRoot(const char* szLabel, int iIndex = -1)
		: CvSaveLayoutScope(szLabel, iIndex, true)
	{}
};

#endif // CVSAVELAYOUT_H
