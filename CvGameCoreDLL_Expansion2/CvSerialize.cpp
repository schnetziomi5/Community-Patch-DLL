#include "CvGameCoreDLLPCH.h"
#include "CvSerialize.h"

const std::string EmptyString;

namespace
{
	struct CvSyncVarNameLess
	{
		bool operator()(const char* lhs, const char* rhs) const
		{
			return strcmp(lhs, rhs) < 0;
		}
	};
}

const std::string& CvSyncVarSharedName(const char* name)
{
	// Keyed by the SYNC_ARCHIVE_VAR string literals, which outlive the map; map nodes never move, so the returned
	// reference stays valid. Function-local statics are not thread safe in VS2008: sync vars are only built on the game thread.
	typedef std::map<const char*, std::string, CvSyncVarNameLess> NameMap;
	static NameMap s_names;
	NameMap::iterator it = s_names.find(name);
	if (it == s_names.end())
		it = s_names.insert(NameMap::value_type(name, std::string(name))).first;
	return it->second;
}

void CvSyncArchiveCollectDeltas(FAutoArchive& syncArchive, const std::vector<FAutoVariableBase*>& vars)
{
	for (std::vector<FAutoVariableBase*>::const_iterator it = vars.begin(); it != vars.end(); ++it)
	{
		ICvSyncVar& syncVar = static_cast<ICvSyncVar&>(*(*it));
		if (syncVar.hasDelta())
		{
			syncArchive.touch(syncVar);
			syncVar.clearDelta();
		}
	}
}

void CvSyncVarLogDesync(const ICvSyncVar& var, const std::string& remoteValue, const std::string& containerContext)
{
	// Deduplication and cascade detection
	// These are shared by all sync vars, so FIRST and CASCADE cover every variable in the turn.
	static std::map<std::string, int> s_desyncCountThisTurn;
	static std::map<int, std::pair<std::string, int> > s_firstDesyncPerTurn;
	static int s_lastLoggedTurn = -1;

	int currentTurn = GC.getGame().getGameTurn();

	// Clear tracking on new turn
	if (currentTurn != s_lastLoggedTurn)
	{
		s_desyncCountThisTurn.clear();
		s_lastLoggedTurn = currentTurn;
	}

	std::string logKey = var.name();
	int desyncCount = s_desyncCountThisTurn[logKey]++;

	// Only log first occurrence and a summary after that
	if (desyncCount == 0)
	{
		// Desync logging with available context
		std::ostringstream logMsg;
		logMsg << "[DESYNC_DETECTED";

		// Cascade detection - mark first desync
		if (s_firstDesyncPerTurn.find(currentTurn) == s_firstDesyncPerTurn.end())
		{
			logMsg << " - FIRST";
			s_firstDesyncPerTurn[currentTurn] = std::make_pair(var.name(), currentTurn);
		}
		else
		{
			logMsg << " - CASCADE";
		}

		logMsg << "] Variable=" << var.name()
		       << " | Turn=" << currentTurn
		       << " | Player=" << GC.getGame().getActivePlayer()
		       << " | Host=" << (gDLL->IsHost() ? "YES" : "NO")
		       << " | Local=" << var.toString()
		       << " | Remote=" << remoteValue;

		// Add container-specific context
		if (!containerContext.empty()) {
			logMsg << " | Context=" << containerContext;
		}

		// Show what first desync was if this is cascading
		if (s_firstDesyncPerTurn.find(currentTurn) != s_firstDesyncPerTurn.end() &&
		    s_firstDesyncPerTurn[currentTurn].first != var.name())
		{
			logMsg << " | First desync: " << s_firstDesyncPerTurn[currentTurn].first;
		}

		gGlobals.getDLLIFace()->netMessageDebugLog(logMsg.str());
		gGlobals.getGame().setDesynced(true);
	}
	else if (desyncCount == 1)
	{
		// Log suppression notice once
		std::ostringstream logMsg;
		logMsg << "[DESYNC_REPEATED] Variable=" << var.name()
		       << " | Turn=" << currentTurn
		       << " (suppressing further duplicates this turn)";
		gGlobals.getDLLIFace()->netMessageDebugLog(logMsg.str());
	}
	// After 2nd occurrence, suppress completely
}

std::string CvSyncVarDebugDump(const ICvSyncVar& var, const std::vector<std::pair<std::string, std::string> >& callStacks, const std::string& containerContext, const std::string* remoteValue)
{
	std::string result = var.FAutoVariableBase::debugDump(callStacks);
	result += std::string("\n") + containerContext + std::string("\n");
	if (remoteValue)
	{
		result += std::string("local value=") + var.toString() + "\n";
		result += std::string("remote value=") + *remoteValue + "\n";
	}
	return result;
}

//------------------------------------------------------------------------------
// Save layout log (see CvSaveLayout.h)

// The DLL's own load address, to log call sites as offsets into the DLL.
extern "C" IMAGE_DOS_HEADER __ImageBase;

bool CvSaveLayout::s_bRecording = false;

namespace
{
	struct SaveLayoutSection
	{
		std::string strPath; // empty for sections deeper than the log depth
		unsigned int uStart; // offset in s_saveLayoutData
		unsigned int uUnnamedChildren;
		const void* pCallSite;
	};

	// VP_SAVE_LAYOUT_LOG, read once: -1 not read yet, 0 off, else the deepest level that is logged.
	int s_iSaveLayoutDepth = -1;
	std::vector<SaveLayoutSection> s_saveLayoutStack;
	std::vector<unsigned char> s_saveLayoutData; // the current root's data
	FILE* s_pSaveLayoutLog = NULL;

	int SaveLayoutDepth()
	{
		if (s_iSaveLayoutDepth < 0)
		{
			char szValue[16];
			DWORD dwLen = GetEnvironmentVariableA("VP_SAVE_LAYOUT_LOG", szValue, _countof(szValue));
			int iDepth = (dwLen > 0 && dwLen < _countof(szValue)) ? atoi(szValue) : 0;
			s_iSaveLayoutDepth = iDepth > 0 ? iDepth : 0;
		}
		return s_iSaveLayoutDepth;
	}

	// Opens Logs\SaveLayout.log (next to the cache folder) once per session. Written directly rather than through
	// the log manager so that it does not depend on the game's logging switch.
	bool OpenSaveLayoutLog()
	{
		if (s_pSaveLayoutLog)
			return true;
		const char* szCacheFolder = gDLL ? gDLL->GetCacheFolderPath() : NULL;
		if (!szCacheFolder || szCacheFolder[0] == '\0')
			return false;
		std::string strPath(szCacheFolder);
		// Drop the trailing separator, then the "cache" component.
		while (!strPath.empty() && (strPath[strPath.size() - 1] == '\\' || strPath[strPath.size() - 1] == '/'))
			strPath.erase(strPath.size() - 1);
		while (!strPath.empty() && strPath[strPath.size() - 1] != '\\' && strPath[strPath.size() - 1] != '/')
			strPath.erase(strPath.size() - 1);
		strPath += "Logs\\SaveLayout.log";
		wchar_t wszPath[MAX_PATH * 2];
		if (MultiByteToWideChar(CP_UTF8, 0, strPath.c_str(), -1, wszPath, _countof(wszPath)) <= 0
			|| _wfopen_s(&s_pSaveLayoutLog, wszPath, L"w") != 0)
			s_pSaveLayoutLog = NULL;
		return s_pSaveLayoutLog != NULL;
	}
}

void CvSaveLayout::feed(const void* pData, unsigned int uBytes)
{
	const unsigned char* pBytes = static_cast<const unsigned char*>(pData);
	s_saveLayoutData.insert(s_saveLayoutData.end(), pBytes, pBytes + uBytes);
}

bool CvSaveLayout::enter(const char* szLabel, int iIndex, const void* pCallSite, bool bRoot)
{
	if (bRoot)
	{
		if (SaveLayoutDepth() <= 0)
			return false;
		if (!OpenSaveLayoutLog())
			return false;
		// A root starts afresh, also after a save that threw part way.
		s_saveLayoutStack.clear();
		s_saveLayoutData.clear();
		s_bRecording = true;
	}
	else if (!s_bRecording)
		return false;

	SaveLayoutSection section;
	section.uStart = (unsigned int)s_saveLayoutData.size();
	section.uUnnamedChildren = 0;
	section.pCallSite = pCallSite;

	SaveLayoutSection* pParent = s_saveLayoutStack.empty() ? NULL : &s_saveLayoutStack.back();
	char szName[64];
	if (!szLabel)
		_snprintf_s(szName, _countof(szName), _TRUNCATE, "#%u", pParent ? pParent->uUnnamedChildren++ : 0u);
	else if (iIndex >= 0)
		_snprintf_s(szName, _countof(szName), _TRUNCATE, "%s[%d]", szLabel, iIndex);
	else
		_snprintf_s(szName, _countof(szName), _TRUNCATE, "%s", szLabel);

	if ((int)s_saveLayoutStack.size() <= SaveLayoutDepth())
	{
		if (pParent)
			section.strPath = pParent->strPath + "/" + szName;
		else
			section.strPath = szName;
	}

	if (bRoot)
		fprintf(s_pSaveLayoutLog, "# root %s turn %d\n", szName, GC.getGame().getGameTurn());

	s_saveLayoutStack.push_back(section);
	return true;
}

void CvSaveLayout::leave()
{
	if (s_saveLayoutStack.empty())
		return;

	const SaveLayoutSection& section = s_saveLayoutStack.back();
	if (!section.strPath.empty())
	{
		const unsigned int uEnd = (unsigned int)s_saveLayoutData.size();
		unsigned int uHash = 2166136261u; // FNV-1a 32
		for (unsigned int i = section.uStart; i < uEnd; ++i)
		{
			uHash ^= s_saveLayoutData[i];
			uHash *= 16777619u;
		}

		char szSite[16] = "-";
		if (section.pCallSite)
			_snprintf_s(szSite, _countof(szSite), _TRUNCATE, "%08X", (unsigned int)((const char*)section.pCallSite - (const char*)&__ImageBase));

		fprintf(s_pSaveLayoutLog, "%s\t%u\t%u\t%08X\t%s\n", section.strPath.c_str(), section.uStart, uEnd - section.uStart, uHash, szSite);
	}

	s_saveLayoutStack.pop_back();
	if (s_saveLayoutStack.empty())
	{
		s_bRecording = false;
		std::vector<unsigned char>().swap(s_saveLayoutData);
		fflush(s_pSaveLayoutLog);
	}
}
