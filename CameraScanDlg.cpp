// CameraScanDlg.cpp : implementation file
//
// Searches the local network for IP cameras and enumerates the channels of a DVR/NVR:
// - ONVIF WS-Discovery (UDP multicast 239.255.255.250:3702), the same discovery
//   used by the ONVIF Device Manager, returns name and hardware of the cameras
// - TCP scan of the common RTSP ports of all hosts of the local IPv4 subnets
// - RTSP DESCRIBE (with Basic and Digest authentication) to find the stream path

#include "stdafx.h"
#include "uimager.h"
#include "CameraScanDlg.h"
#include "HostPortDlg.h"
#include "VideoDeviceDoc.h"
#include "CMD5.h"
#include <iphlpapi.h>
#include <wincrypt.h>

#ifdef _DEBUG
#define new DEBUG_NEW
#undef THIS_FILE
static char THIS_FILE[] = __FILE__;
#endif

#ifdef VIDEODEVICEDOC

#pragma comment(lib, "iphlpapi.lib")

#define WM_SCAN_FOUND		(WM_USER + 770)	// lParam = CFoundCamera* (the receiver deletes it)
#define WM_SCAN_STATUS		(WM_USER + 771)	// lParam = CString* (the receiver deletes it)
#define WM_SCAN_DONE		(WM_USER + 772)

// Ports scanned on each host of the network. The first LAN_RTSP_PORTS_COUNT ports are
// RTSP ports (if a camera does not answer on 554 the next ones are tried), the last two
// are the HTTP and the stream port of the ESP32-CAM (esp32-cam-webserver).
// The open ports are stored in a DWORD mask (the ONVIF discovery finds the cameras
// that are not listening on one of these)
static const int LAN_PORTS[] = { 554, 8554, 10554, 5543, 5544, 555, 7070, 88, 8000, 8899, 80, 81 };
static const int LAN_PORTS_COUNT = sizeof(LAN_PORTS) / sizeof(LAN_PORTS[0]);
#define LAN_RTSP_PORTS_COUNT	10
#define LAN_PORT_IDX_HTTP		10
#define LAN_PORT_IDX_STREAM		11

// Stream paths that are tried to find out the RTSP url of a camera
static const LPCTSTR RTSP_PATHS[] =
{
	_T("/11"),
	_T("/onvif1"),
	_T("/live/ch0"),
	_T("/1"),			// Yoosee/Gwell GWIPC
	_T("/onvif2"),		// Yoosee/Gwell sub stream
	_T("/Streaming/Channels/101"),
	_T("/cam/realmonitor?channel=1&subtype=0"),
	_T("/h264Preview_01_main"),
	_T("/unicast/c1/s0/live"),
	_T("/live/ch00_0"),
	_T("/stream1"),
	_T("/stream"),
	_T("/video1"),
	_T("/live"),
	_T("/h264"),
	_T("/videoMain"),
	_T("/cam1/h264"),
	_T("/live1.sdp"),
	_T("/profile1/media.smp"),
	_T("/MediaInput/h264"),
	_T("/axis-media/media.amp"),
	_T("/ch01.264")
};
static const int RTSP_PATHS_COUNT = sizeof(RTSP_PATHS) / sizeof(RTSP_PATHS[0]);

// DVR/NVR channel paths, %d is the channel number starting from 1
struct CDvrTemplate
{
	LPCTSTR m_sPath;
	LPCTSTR m_sName;
};
static const CDvrTemplate DVR_TEMPLATES[] =
{
	{ _T("/Streaming/Channels/%d01"),				_T("Hikvision") },
	{ _T("/cam/realmonitor?channel=%d&subtype=0"),	_T("Dahua / Amcrest / Lorex") },
	{ _T("/h264Preview_%02d_main"),					_T("Reolink") },
	{ _T("/unicast/c%d/s0/live"),					_T("Uniview") },
	{ _T("/axis-media/media.amp?camera=%d"),		_T("Axis") },
	{ _T("/live/ch%02d_0"),							_T("Generic /live/chNN_0") }
};
static const int DVR_TEMPLATES_COUNT = sizeof(DVR_TEMPLATES) / sizeof(DVR_TEMPLATES[0]);
#define DVR_MAX_CHANNELS	64

// Camera maker list entries (CHostPortDlg) that are selected from the RTSP path
struct CMakerPath
{
	LPCTSTR m_sPath;
	int m_nMode;
	LPCTSTR m_sName;
};
static const CMakerPath MAKER_PATHS[] =
{
	{ _T("/11"),									CVideoDeviceDoc::GENERIC_1_RTSP,		_T("Generic /11") },
	{ _T("/onvif1"),								CVideoDeviceDoc::GENERIC_2_RTSP,		_T("Generic /onvif1") },
	{ _T("/live/ch0"),							CVideoDeviceDoc::GENERIC_3_RTSP,		_T("Generic /live/ch0") },
	{ _T("/1"),									CVideoDeviceDoc::GENERIC_7_RTSP,		_T("Generic /1 (Yoosee/Gwell)") },
	{ _T("/onvif2"),								CVideoDeviceDoc::GENERIC_8_RTSP,		_T("Generic /onvif2 (Yoosee/Gwell)") },
	{ _T("/Streaming/Channels/101"),				CVideoDeviceDoc::HIKVISION_RTSP,		_T("Hikvision") },
	{ _T("/cam/realmonitor?channel=1&subtype=0"),	CVideoDeviceDoc::AMCREST_RTSP,			_T("Amcrest / Dahua / Lorex") },
	{ _T("/h264Preview_01_main"),				CVideoDeviceDoc::REOLINK_H264_RTSP,		_T("Reolink") },
	{ _T("/live/ch00_0"),						CVideoDeviceDoc::UBIQUITI_RTSP,			_T("Ubiquiti") },
	{ _T("/stream1"),								CVideoDeviceDoc::TPLINK_TAPO_RTSP,		_T("TP-Link Tapo") },
	{ _T("/videoMain"),							CVideoDeviceDoc::FOSCAM_RTSP,			_T("Foscam") },
	{ _T("/h264"),								CVideoDeviceDoc::ACTI_RTSP,				_T("ACTi / Bosch") },
	{ _T("/live1.sdp"),							CVideoDeviceDoc::DLINK_LIVE1_RTSP,		_T("D-Link") },
	{ _T("/profile1/media.smp"),				CVideoDeviceDoc::SAMSUNG_PROFILE1_RTSP,	_T("Samsung") },
	{ _T("/MediaInput/h264"),					CVideoDeviceDoc::PANASONIC_RTSP,		_T("Panasonic") },
	{ _T("/axis-media/media.amp"),				CVideoDeviceDoc::AXIS_RTSP,				_T("Axis") },
	{ _T("/live"),								CVideoDeviceDoc::DAHUA_RTSP,			_T("Dahua / Wyze") }
};
static const int MAKER_PATHS_COUNT = sizeof(MAKER_PATHS) / sizeof(MAKER_PATHS[0]);

// Every RTSP entry of the camera maker list (CHostPortDlg) with its stream path, one entry per different path.
// This is what the Spy alternates through: makers with the same path are tried once
struct CRtspMaker
{
	CString m_sPath;
	int m_nMode;
	CString m_sName;
};

static void GetRtspMakers(const CString& sUser, const CString& sPass, CArray<CRtspMaker, const CRtspMaker&>& a)
{
	a.RemoveAll();
	CArray<CDeviceTypeModePair> Modes;
	CHostPortDlg::InitDeviceTypeModeArrayForCB(Modes);
	for (int i = 0; i < Modes.GetSize(); i++)
	{
		const CDeviceTypeModePair& Pair = Modes[i];
		if (Pair.m_sMode.Find(_T("(RTSP)")) < 0)
			continue; // http motion jpeg / snapshots entry
		BOOL bCredentialAlreadyAdded = FALSE;
		CString sPath = CVideoDeviceDoc::GetRtspPathAndQuery(	(CVideoDeviceDoc::NetworkDeviceTypeMode)Pair.m_dwMode,
																TRUE, sUser, sPass, bCredentialAlreadyAdded);
		if (sPath.IsEmpty() || sPath == _T("/"))
			continue; // no fixed path (or a path that every camera answers)
		BOOL bKnown = FALSE;
		for (int j = 0; j < a.GetSize(); j++)
		{
			if (a[j].m_sPath.CompareNoCase(sPath) == 0)
			{
				bKnown = TRUE;
				break;
			}
		}
		if (bKnown)
			continue;
		CRtspMaker m;
		m.m_sPath = sPath;
		m.m_nMode = (int)Pair.m_dwMode;
		m.m_sName = Pair.m_sMode;
		m.m_sName.Replace(_T(" (RTSP)"), _T(""));
		a.Add(m);
	}
}

// Path without the query part that only selects the transport (/ch01.264?ptype=tcp)
static CString StripTransportQuery(const CString& sPath)
{
	int nPos = sPath.Find(_T("?ptype="));
	return (nPos >= 0) ? sPath.Left(nPos) : sPath;
}

int CCameraScanner::ModeFromRtspPath(const CString& sPath, CString* psMakerName)
{
	for (int i = 0; i < MAKER_PATHS_COUNT; i++)
	{
		if (sPath.CompareNoCase(MAKER_PATHS[i].m_sPath) == 0)
		{
			if (psMakerName)
				*psMakerName = MAKER_PATHS[i].m_sName;
			return MAKER_PATHS[i].m_nMode;
		}
	}

	// Any other entry of the camera maker list
	CArray<CRtspMaker, const CRtspMaker&> Makers;
	GetRtspMakers(CString(), CString(), Makers);
	for (int i = 0; i < Makers.GetSize(); i++)
	{
		if (sPath.CompareNoCase(Makers[i].m_sPath) == 0 ||
			StripTransportQuery(Makers[i].m_sPath).CompareNoCase(StripTransportQuery(sPath)) == 0)
		{
			if (psMakerName)
				*psMakerName = Makers[i].m_sName;
			return Makers[i].m_nMode;
		}
	}
	return -1;
}

/////////////////////////////////////////////////////////////////////////////
// Helpers

static CString IpToString(DWORD dwIp)
{
	CString s;
	s.Format(_T("%u.%u.%u.%u"), (dwIp >> 24) & 0xFF, (dwIp >> 16) & 0xFF, (dwIp >> 8) & 0xFF, dwIp & 0xFF);
	return s;
}

static BOOL ResolveHost(const CString& sHost, SOCKADDR_STORAGE& addr, int& nAddrLen)
{
	memset(&addr, 0, sizeof(addr));
	if (!CNetCom::StringToAddress(sHost, _T("0"), (sockaddr*)&addr))
		return FALSE;
	nAddrLen = (addr.ss_family == AF_INET6) ? (int)sizeof(SOCKADDR_IN6) : (int)sizeof(SOCKADDR_IN);
	return TRUE;
}

static BOOL IsExcluded(const CStringArray& saExcludeHosts, const CString& sHost)
{
	for (int i = 0; i < saExcludeHosts.GetSize(); i++)
	{
		if (saExcludeHosts[i].CompareNoCase(sHost) == 0)
			return TRUE;
	}
	return FALSE;
}

// Connects with a timeout, the returned socket is in blocking mode with send and receive timeouts
static SOCKET ConnectTimeout(const SOCKADDR_STORAGE& addr, int nAddrLen, int nPort, DWORD dwTimeoutMs)
{
	SOCKET s = ::socket(addr.ss_family, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET)
		return INVALID_SOCKET;
	u_long ulNonBlocking = 1;
	::ioctlsocket(s, FIONBIO, &ulNonBlocking);
	SOCKADDR_STORAGE a = addr;
	SetSockAddrPort(a, nPort);
	if (::connect(s, (sockaddr*)&a, nAddrLen) != 0)
	{
		if (::WSAGetLastError() != WSAEWOULDBLOCK)
		{
			::closesocket(s);
			return INVALID_SOCKET;
		}
		fd_set wfds;
		fd_set efds;
		FD_ZERO(&wfds);
		FD_ZERO(&efds);
		FD_SET(s, &wfds);
		FD_SET(s, &efds);
		timeval tv;
		tv.tv_sec = (long)(dwTimeoutMs / 1000);
		tv.tv_usec = (long)((dwTimeoutMs % 1000) * 1000);
		if (::select(0, NULL, &wfds, &efds, &tv) <= 0 || !FD_ISSET(s, &wfds))
		{
			::closesocket(s);
			return INVALID_SOCKET;
		}
	}
	ulNonBlocking = 0;
	::ioctlsocket(s, FIONBIO, &ulNonBlocking);
	DWORD dwIoTimeoutMs = 2000;
	::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&dwIoTimeoutMs, sizeof(dwIoTimeoutMs));
	::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&dwIoTimeoutMs, sizeof(dwIoTimeoutMs));
	return s;
}

static CStringA Base64Encode(const CStringA& s)
{
	static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	CStringA out;
	int n = s.GetLength();
	for (int i = 0; i < n; i += 3)
	{
		DWORD v = ((DWORD)(BYTE)s[i]) << 16;
		if (i + 1 < n)
			v |= ((DWORD)(BYTE)s[i + 1]) << 8;
		if (i + 2 < n)
			v |= (DWORD)(BYTE)s[i + 2];
		out += tbl[(v >> 18) & 63];
		out += tbl[(v >> 12) & 63];
		out += (i + 1 < n) ? tbl[(v >> 6) & 63] : '=';
		out += (i + 2 < n) ? tbl[v & 63] : '=';
	}
	return out;
}

static CStringA Md5Hex(CMD5& md5, const CStringA& s)
{
	CMD5Hash hash;
	md5.Hash((const BYTE*)(LPCSTR)s, (DWORD)s.GetLength(), hash);
	return CStringA(hash.Format(FALSE));
}

static CStringA GetQuotedParam(const CStringA& sLine, const char* pszName)
{
	CStringA sLower(sLine);
	sLower.MakeLower();
	CStringA sKey(pszName);
	sKey += "=\"";
	int nPos = sLower.Find(sKey);
	if (nPos < 0)
		return CStringA();
	nPos += sKey.GetLength();
	int nEnd = sLine.Find('"', nPos);
	if (nEnd < 0)
		return CStringA();
	return sLine.Mid(nPos, nEnd - nPos);
}

static void GetAuthChallenges(const CStringA& sResponse, CStringA& sDigest, CStringA& sBasic)
{
	sDigest.Empty();
	sBasic.Empty();
	CStringA sLower(sResponse);
	sLower.MakeLower();
	int nPos = 0;
	while ((nPos = sLower.Find("www-authenticate:", nPos)) >= 0)
	{
		int nEnd = sLower.Find("\r\n", nPos);
		if (nEnd < 0)
			nEnd = sLower.GetLength();
		CStringA sLine(sResponse.Mid(nPos + 17, nEnd - nPos - 17)); // original case for realm and nonce
		sLine.Trim();
		CStringA sLineLower(sLine);
		sLineLower.MakeLower();
		if (sLineLower.Left(6) == "digest")
			sDigest = sLine;
		else if (sLineLower.Left(5) == "basic")
			sBasic = sLine;
		nPos = nEnd;
	}
}

static CStringA BuildDigestAuth(const CStringA& sChallenge, const CStringA& sUser, const CStringA& sPass, const CStringA& sUri, const char* pszMethod = "DESCRIBE")
{
	CStringA sRealm(GetQuotedParam(sChallenge, "realm"));
	CStringA sNonce(GetQuotedParam(sChallenge, "nonce"));
	CStringA sQop(GetQuotedParam(sChallenge, "qop"));
	CStringA sOpaque(GetQuotedParam(sChallenge, "opaque"));
	CMD5 md5;
	CStringA sHa1(Md5Hex(md5, sUser + ":" + sRealm + ":" + sPass));
	CStringA sHa2(Md5Hex(md5, CStringA(pszMethod) + ":" + sUri));
	CStringA sAuth;
	if (sQop.Find("auth") >= 0)
	{
		const char* pszNc = "00000001";
		const char* pszCnonce = "6f8d3c2a";
		CStringA sResponse(Md5Hex(md5, sHa1 + ":" + sNonce + ":" + pszNc + ":" + pszCnonce + ":auth:" + sHa2));
		sAuth.Format("Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\", qop=auth, nc=%s, cnonce=\"%s\"",
					(LPCSTR)sUser, (LPCSTR)sRealm, (LPCSTR)sNonce, (LPCSTR)sUri, (LPCSTR)sResponse, pszNc, pszCnonce);
	}
	else
	{
		CStringA sResponse(Md5Hex(md5, sHa1 + ":" + sNonce + ":" + sHa2));
		sAuth.Format("Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\"",
					(LPCSTR)sUser, (LPCSTR)sRealm, (LPCSTR)sNonce, (LPCSTR)sUri, (LPCSTR)sResponse);
	}
	if (!sOpaque.IsEmpty())
		sAuth += ", opaque=\"" + sOpaque + "\"";
	return sAuth;
}

static CStringA BuildDescribe(const CStringA& sUri, int nCSeq, const CStringA& sAuth)
{
	CStringA s;
	s.Format("DESCRIBE %s RTSP/1.0\r\nCSeq: %d\r\nAccept: application/sdp\r\nUser-Agent: ContaCam\r\n", (LPCSTR)sUri, nCSeq);
	if (!sAuth.IsEmpty())
		s += "Authorization: " + sAuth + "\r\n";
	s += "\r\n";
	return s;
}

// Returns the RTSP status code, 0 on network error or if the answer is not RTSP
static int RtspRequest(const SOCKADDR_STORAGE& addr, int nAddrLen, int nPort, const CStringA& sRequest, CStringA& sResponse)
{
	sResponse.Empty();
	SOCKET s = ConnectTimeout(addr, nAddrLen, nPort, 1500);
	if (s == INVALID_SOCKET)
		return 0;
	int nCode = 0;
	if (::send(s, (LPCSTR)sRequest, sRequest.GetLength(), 0) > 0)
	{
		char buf[1024];
		while (sResponse.GetLength() < 8192)
		{
			int nRead = ::recv(s, buf, sizeof(buf), 0);
			if (nRead <= 0)
				break;
			sResponse += CStringA(buf, nRead);
			if (sResponse.Find("\r\n\r\n") >= 0)
				break;
		}
		if (sResponse.Left(5) == "RTSP/")
		{
			int nSpace = sResponse.Find(' ');
			if (nSpace > 0)
				nCode = atoi((LPCSTR)sResponse.Mid(nSpace + 1));
		}
	}
	::closesocket(s);
	return nCode;
}

// RTSP DESCRIBE of the given path, answers to a 401 with Digest or Basic authentication
// Returns the RTSP status code (200 = stream exists), 0 on network error
static int RtspDescribe(const SOCKADDR_STORAGE& addr,
						int nAddrLen,
						const CString& sHost,
						int nPort,
						const CString& sPath,
						const CString& sUser,
						const CString& sPass)
{
	CString sUrl;
	int nDummyPort;
	int nDummyMode;
	CHostPortDlg::MakeUrl(sHost, nPort, sPath, CVideoDeviceDoc::URL_RTSP, sUrl, nDummyPort, nDummyMode);
	CStringA sUri(sUrl);
	CStringA sResponse;
	int nCode = RtspRequest(addr, nAddrLen, nPort, BuildDescribe(sUri, 1, CStringA()), sResponse);
	if (nCode != 401 || sUser.IsEmpty())
		return nCode;
	CStringA sDigest;
	CStringA sBasic;
	GetAuthChallenges(sResponse, sDigest, sBasic);
	CStringA sUserA(sUser);
	CStringA sPassA(sPass);
	CStringA sAuth;
	if (!sDigest.IsEmpty())
		sAuth = BuildDigestAuth(sDigest, sUserA, sPassA, sUri);
	else if (!sBasic.IsEmpty())
		sAuth = "Basic " + Base64Encode(sUserA + ":" + sPassA);
	else
		return nCode;
	return RtspRequest(addr, nAddrLen, nPort, BuildDescribe(sUri, 2, sAuth), sResponse);
}

/////////////////////////////////////////////////////////////////////////////
// RTSP transport test: DESCRIBE + SETUP on the same connection, in the
// sequence TCP/UDP, TCP, UDP, Sem (camera default). Nothing is played: a
// TEARDOWN closes the session right after a successful SETUP

// One request/answer on an open RTSP connection, the answer includes the body (Content-Length)
static int RtspTransact(SOCKET s, const CStringA& sRequest, CStringA& sResponse)
{
	sResponse.Empty();
	if (::send(s, (LPCSTR)sRequest, sRequest.GetLength(), 0) <= 0)
		return 0;
	char buf[2048];
	while (sResponse.GetLength() < 65536)
	{
		int nHeaderEnd = sResponse.Find("\r\n\r\n");
		if (nHeaderEnd >= 0)
		{
			CStringA sLower(sResponse.Left(nHeaderEnd));
			sLower.MakeLower();
			int nLen = 0;
			int nPos = sLower.Find("content-length:");
			if (nPos >= 0)
				nLen = atoi((LPCSTR)sLower.Mid(nPos + 15));
			if (sResponse.GetLength() >= nHeaderEnd + 4 + nLen)
				break;
		}
		int nRead = ::recv(s, buf, sizeof(buf), 0);
		if (nRead <= 0)
			break;
		sResponse += CStringA(buf, nRead);
	}
	if (sResponse.Left(5) != "RTSP/")
		return 0;
	int nSpace = sResponse.Find(' ');
	return (nSpace > 0) ? atoi((LPCSTR)sResponse.Mid(nSpace + 1)) : 0;
}

// Value of a header (pszName in lower case, without colon), up to the first ';' if bCutParams
static CStringA GetRtspHeader(const CStringA& sResponse, const char* pszName, BOOL bCutParams)
{
	int nHeaderEnd = sResponse.Find("\r\n\r\n");
	CStringA sHeaders(nHeaderEnd >= 0 ? sResponse.Left(nHeaderEnd) : sResponse);
	CStringA sLower(sHeaders);
	sLower.MakeLower();
	CStringA sKey("\r\n");
	sKey += pszName;
	sKey += ":";
	int nPos = sLower.Find(sKey);
	if (nPos < 0)
		return CStringA();
	nPos += sKey.GetLength();
	int nEnd = sHeaders.Find("\r\n", nPos);
	if (nEnd < 0)
		nEnd = sHeaders.GetLength();
	CStringA sValue(sHeaders.Mid(nPos, nEnd - nPos));
	if (bCutParams && sValue.Find(';') >= 0)
		sValue = sValue.Left(sValue.Find(';'));
	sValue.Trim();
	return sValue;
}

// Control URL of the video track from the SDP of the DESCRIBE answer
static CStringA GetVideoControlUrl(const CStringA& sResponse, const CStringA& sRequestUri)
{
	CStringA sBase(GetRtspHeader(sResponse, "content-base", FALSE));
	if (sBase.IsEmpty())
		sBase = GetRtspHeader(sResponse, "content-location", FALSE);
	if (sBase.IsEmpty())
		sBase = sRequestUri;
	int nHeaderEnd = sResponse.Find("\r\n\r\n");
	CStringA sSdp(nHeaderEnd >= 0 ? sResponse.Mid(nHeaderEnd + 4) : CStringA());
	CStringA sSdpLower(sSdp);
	sSdpLower.MakeLower();
	int nMedia = sSdpLower.Find("m=video");
	if (nMedia < 0)
		nMedia = sSdpLower.Find("m=");
	if (nMedia < 0)
		return sBase;
	int nNextMedia = sSdpLower.Find("\nm=", nMedia + 2);
	int nControl = sSdpLower.Find("a=control:", nMedia);
	if (nControl < 0 || (nNextMedia >= 0 && nControl > nNextMedia))
		return sBase;
	nControl += 10;
	int nEnd = sSdp.Find('\n', nControl);
	if (nEnd < 0)
		nEnd = sSdp.GetLength();
	CStringA sControl(sSdp.Mid(nControl, nEnd - nControl));
	sControl.Trim();
	if (sControl.IsEmpty() || sControl == "*")
		return sBase;
	CStringA sControlLower(sControl);
	sControlLower.MakeLower();
	if (sControlLower.Left(7) == "rtsp://" || sControlLower.Left(8) == "rtsps://")
		return sControl;
	if (sBase.Right(1) == "/")
		return sBase + sControl;
	return sBase + "/" + sControl;
}

static CStringA BuildRtspAuth(const CStringA& sDigest, const CStringA& sBasicAuth, const CStringA& sUser, const CStringA& sPass, const CStringA& sUri, const char* pszMethod)
{
	if (!sDigest.IsEmpty())
		return BuildDigestAuth(sDigest, sUser, sPass, sUri, pszMethod);
	return sBasicAuth;
}

// nTransport: 0 TCP/UDP, 1 TCP, 2 UDP, 3 Sem (camera default). Returns the RTSP code of the SETUP
// (200 = accepted), 0 if the connection or the DESCRIBE failed
static int RtspTestTransport(	const SOCKADDR_STORAGE& addr, int nAddrLen, int nPort, const CString& sUrl,
								const CString& sUser, const CString& sPass, int nTransport)
{
	static const char* TRANSPORT_HEADERS[] = {
		"RTP/AVP/TCP;unicast;interleaved=0-1,RTP/AVP;unicast;client_port=50000-50001",	// TCP/UDP: TCP first, UDP if refused
		"RTP/AVP/TCP;unicast;interleaved=0-1",											// TCP only
		"RTP/AVP;unicast;client_port=50000-50001",										// UDP only
		"RTP/AVP" };																	// Sem: the camera chooses
	if (nTransport < 0 || nTransport > 3)
		return 0;
	SOCKET s = ConnectTimeout(addr, nAddrLen, nPort, 1500);
	if (s == INVALID_SOCKET)
		return 0;
	CStringA sUri(sUrl);
	CStringA sUserA(sUser);
	CStringA sPassA(sPass);
	CStringA sDigest, sBasic, sBasicAuth, sResponse, sRequest;
	int nCSeq = 1;

	// DESCRIBE (with authentication if asked)
	int nCode = RtspTransact(s, BuildDescribe(sUri, nCSeq++, CStringA()), sResponse);
	if (nCode == 401 && !sUser.IsEmpty())
	{
		GetAuthChallenges(sResponse, sDigest, sBasic);
		if (sDigest.IsEmpty() && !sBasic.IsEmpty())
			sBasicAuth = "Basic " + Base64Encode(sUserA + ":" + sPassA);
		nCode = RtspTransact(s, BuildDescribe(sUri, nCSeq++, BuildRtspAuth(sDigest, sBasicAuth, sUserA, sPassA, sUri, "DESCRIBE")), sResponse);
	}
	if (nCode != 200)
	{
		::closesocket(s);
		return 0;
	}

	// SETUP of the video track with the transport to test
	CStringA sControl(GetVideoControlUrl(sResponse, sUri));
	CStringA sDescribeResponse(sResponse);
	for (int nTry = 0; nTry < 2; nTry++)
	{
		sRequest.Format("SETUP %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: ContaCam\r\nTransport: %s\r\n",
						(LPCSTR)sControl, nCSeq++, TRANSPORT_HEADERS[nTransport]);
		CStringA sAuth(BuildRtspAuth(sDigest, sBasicAuth, sUserA, sPassA, sControl, "SETUP"));
		if (!sAuth.IsEmpty())
			sRequest += "Authorization: " + sAuth + "\r\n";
		sRequest += "\r\n";
		nCode = RtspTransact(s, sRequest, sResponse);
		if (nCode != 401 || sUser.IsEmpty() || nTry > 0)
			break;
		GetAuthChallenges(sResponse, sDigest, sBasic); // new nonce
		if (sDigest.IsEmpty() && !sBasic.IsEmpty())
			sBasicAuth = "Basic " + Base64Encode(sUserA + ":" + sPassA);
	}

	// Close the session that has just been created
	if (nCode == 200)
	{
		CStringA sSession(GetRtspHeader(sResponse, "session", TRUE));
		sRequest.Format("TEARDOWN %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: ContaCam\r\n", (LPCSTR)sUri, nCSeq++);
		if (!sSession.IsEmpty())
			sRequest += "Session: " + sSession + "\r\n";
		CStringA sAuth(BuildRtspAuth(sDigest, sBasicAuth, sUserA, sPassA, sUri, "TEARDOWN"));
		if (!sAuth.IsEmpty())
			sRequest += "Authorization: " + sAuth + "\r\n";
		sRequest += "\r\n";
		CStringA sDummy;
		RtspTransact(s, sRequest, sDummy);
	}
	::closesocket(s);
	return nCode;
}

static const LPCTSTR SPY_TRANSPORT_NAMES[] = { _T("TCP/UDP"), _T("TCP"), _T("UDP"), _T("Sem") };

// Tests the found RTSP configuration with the four transports (in this order) and records the result
static void TestRtspTransports(CScanSink& sink, const SOCKADDR_STORAGE& addr, int nAddrLen, CFoundCamera& cam, const CString& sUser, const CString& sPass)
{
	if (cam.m_sUrl.IsEmpty() || sink.IsCancelled())
		return;
	cam.m_nTransportMask = 0;
	CString sSummary;
	for (int t = 0; t < 4; t++)
	{
		if (sink.IsCancelled())
			break;
		CString sTest;
		sTest.Format(_T("RTSP porta %d (%s): testando transporte %s..."), cam.m_nPort, cam.m_sMaker.IsEmpty() ? _T("Autom\u00e1tico") : (LPCTSTR)cam.m_sMaker, SPY_TRANSPORT_NAMES[t]);
		sink.OnStatus(sTest);
		int nCode = RtspTestTransport(addr, nAddrLen, cam.m_nPort, cam.m_sUrl, sUser, sPass, t);
		CString sResult;
		if (nCode == 200)
		{
			cam.m_nTransportMask |= (1 << t);
			sResult.Format(_T("    transporte %s: OK"), SPY_TRANSPORT_NAMES[t]);
		}
		else if (nCode == 0)
			sResult.Format(_T("    transporte %s: sem resposta"), SPY_TRANSPORT_NAMES[t]);
		else
			sResult.Format(_T("    transporte %s: recusado (c\u00f3digo %d)"), SPY_TRANSPORT_NAMES[t], nCode);
		sink.OnStatus(sResult);
		sSummary += (sSummary.IsEmpty() ? _T("") : _T(", ")) + CString(SPY_TRANSPORT_NAMES[t]) + (nCode == 200 ? _T(" OK") : _T(" falhou"));
	}
	if (!sSummary.IsEmpty())
		cam.m_sInfo += _T(", transportes: ") + sSummary;
}

// Value of the Server header answered to an RTSP OPTIONS request (brand hint), empty if none
static CString RtspServerHeader(const SOCKADDR_STORAGE& addr, int nAddrLen, const CString& sHost, int nPort)
{
	CString sUrl;
	int nDummyPort;
	int nDummyMode;
	CHostPortDlg::MakeUrl(sHost, nPort, _T(""), CVideoDeviceDoc::URL_RTSP, sUrl, nDummyPort, nDummyMode);
	CStringA sRequest;
	sRequest.Format("OPTIONS %s RTSP/1.0\r\nCSeq: 1\r\nUser-Agent: ContaCam\r\n\r\n", (LPCSTR)CStringA(sUrl));
	CStringA sResponse;
	RtspRequest(addr, nAddrLen, nPort, sRequest, sResponse);
	int nPos = sResponse.Find("\r\nServer:");
	if (nPos < 0)
		return CString();
	nPos += 9;
	int nEnd = sResponse.Find("\r\n", nPos);
	if (nEnd < 0)
		nEnd = sResponse.GetLength();
	CString sServer(sResponse.Mid(nPos, nEnd - nPos));
	sServer.Trim();
	return sServer;
}

// Returns 1 if a stream path has been found, 0 if not found, -1 if a login is required or wrong,
// 2 if the camera answers every path (the path is then a guess)
static int FindRtspPath(const SOCKADDR_STORAGE& addr,
						int nAddrLen,
						const CString& sHost,
						int nPort,
						const CString& sUser,
						const CString& sPass,
						const CString& sInfoHint,
						CScanSink& sink,
						CString& sPathOut)
{
	// Some cameras answer 200 to any path: the first path of the list would always match
	int nBogus = RtspDescribe(addr, nAddrLen, sHost, nPort, _T("/contacam-no-such-stream"), sUser, sPass);
	if (nBogus == 200)
	{
		BOOL bYoosee = (sInfoHint.Find(_T("Yoosee")) >= 0 || sInfoHint.Find(_T("Gwell")) >= 0);
		sPathOut = bYoosee ? _T("/onvif1") : _T("/11");
		return 2;
	}

	// Stream already in use by the camera (second pass of the automatic Spy): look for a different one
	CString sSkipPath;
	int nSkipMode = sink.GetSkipMode(nPort);
	if (nSkipMode >= 0)
	{
		BOOL bDummy = FALSE;
		sSkipPath = CVideoDeviceDoc::GetRtspPathAndQuery((CVideoDeviceDoc::NetworkDeviceTypeMode)nSkipMode, TRUE, sUser, sPass, bDummy);
	}

	// Alternate through all the stream paths: first the most common generic ones, then every camera maker
	// of the camera maker list. Some cameras drop the connection on an unknown path: only give up after
	// several answers in a row are missing
	CStringArray saPaths;
	int i;
	for (i = 0; i < RTSP_PATHS_COUNT; i++)
		saPaths.Add(RTSP_PATHS[i]);
	CArray<CRtspMaker, const CRtspMaker&> Makers;
	GetRtspMakers(sUser, sPass, Makers);
	for (i = 0; i < Makers.GetSize(); i++)
	{
		BOOL bKnown = FALSE;
		for (int j = 0; j < saPaths.GetSize() && !bKnown; j++)
			bKnown = (saPaths[j].CompareNoCase(Makers[i].m_sPath) == 0);
		if (!bKnown)
			saPaths.Add(Makers[i].m_sPath);
	}
	int nNoAnswer = 0;
	for (i = 0; i < saPaths.GetSize(); i++)
	{
		if (sink.IsCancelled())
			return 0;
		if (!sSkipPath.IsEmpty() && StripTransportQuery(saPaths[i]).CompareNoCase(StripTransportQuery(sSkipPath)) == 0)
			continue;
		if (i >= RTSP_PATHS_COUNT && ((i - RTSP_PATHS_COUNT) % 10) == 0)
		{
			CString sStatus;
			sStatus.Format(_T("Testando fabricantes em %s:%d... %d%%"), sHost, nPort, i * 100 / (int)saPaths.GetSize());
			sink.OnStatus(sStatus);
		}
		int nCode = RtspDescribe(addr, nAddrLen, sHost, nPort, saPaths[i], sUser, sPass);
		if (nCode == 200)
		{
			sPathOut = saPaths[i];
			return 1;
		}
		else if (nCode == 401)
			return -1;
		else if (nCode == 0)
		{
			if (++nNoAnswer >= 3)
				return 0; // no answer
		}
		else
			nNoAnswer = 0;
	}
	return 0;
}

// Local IPv4 addresses and netmasks in host byte order
static void GetLocalIpv4(CArray<DWORD, DWORD>& aIps, CArray<DWORD, DWORD>& aMasks)
{
	ULONG ulLen = 0;
	::GetAdaptersInfo(NULL, &ulLen);
	if (ulLen == 0)
		return;
	BYTE* pBuf = new BYTE[ulLen];
	IP_ADAPTER_INFO* pInfo = (IP_ADAPTER_INFO*)pBuf;
	if (::GetAdaptersInfo(pInfo, &ulLen) == NO_ERROR)
	{
		for (IP_ADAPTER_INFO* pAdapter = pInfo; pAdapter != NULL; pAdapter = pAdapter->Next)
		{
			for (IP_ADDR_STRING* pIp = &pAdapter->IpAddressList; pIp != NULL; pIp = pIp->Next)
			{
				DWORD dwIp = ntohl(inet_addr(pIp->IpAddress.String));
				DWORD dwMask = ntohl(inet_addr(pIp->IpMask.String));
				if (dwIp == 0 || dwIp == 0xFFFFFFFF || dwMask == 0 ||
					(dwIp >> 24) == 127 ||			// loopback
					(dwIp >> 16) == 0xA9FE)			// 169.254.x.x link local
					continue;
				aIps.Add(dwIp);
				aMasks.Add(dwMask);
			}
		}
	}
	delete [] pBuf;
}

static CString GetScopeValue(const CStringA& sXml, const char* pszScope)
{
	int nPos = sXml.Find(pszScope);
	if (nPos < 0)
		return CString();
	nPos += (int)strlen(pszScope);
	int nEnd = nPos;
	while (nEnd < sXml.GetLength() && sXml[nEnd] != ' ' && sXml[nEnd] != '<' && sXml[nEnd] != '\r' && sXml[nEnd] != '\n')
		nEnd++;
	return ::UrlDecode(CString(sXml.Mid(nPos, nEnd - nPos)));
}

// ONVIF WS-Discovery, fills mapInfo with host -> "name / hardware"
static void WsDiscovery(CScanSink& sink, const CArray<DWORD, DWORD>& aLocalIps, CMapStringToString& mapInfo)
{
	SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s == INVALID_SOCKET)
		return;
	SOCKADDR_IN local;
	memset(&local, 0, sizeof(local));
	local.sin_family = AF_INET;
	local.sin_addr.s_addr = htonl(INADDR_ANY);
	local.sin_port = 0;
	::bind(s, (sockaddr*)&local, sizeof(local));
	int nTtl = 2;
	::setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&nTtl, sizeof(nTtl));

	SOCKADDR_IN dest;
	memset(&dest, 0, sizeof(dest));
	dest.sin_family = AF_INET;
	dest.sin_port = htons(3702);
	dest.sin_addr.s_addr = inet_addr("239.255.255.250");

	CStringA sProbe;
	sProbe.Format(	"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
					"<e:Envelope xmlns:e=\"http://www.w3.org/2003/05/soap-envelope\""
					" xmlns:w=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\""
					" xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\""
					" xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">"
					"<e:Header><w:MessageID>uuid:5f3a1c2e-7b4d-4e8a-9c1f-%012x</w:MessageID>"
					"<w:To e:mustUnderstand=\"true\">urn:schemas-xmlsoap-org:ws:2005:04:discovery</w:To>"
					"<w:Action e:mustUnderstand=\"true\">http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</w:Action>"
					"</e:Header><e:Body><d:Probe><d:Types>dn:NetworkVideoTransmitter</d:Types></d:Probe></e:Body></e:Envelope>",
					(unsigned int)::GetTickCount());

	// Send the probe through each local interface
	if (aLocalIps.GetSize() == 0)
		::sendto(s, (LPCSTR)sProbe, sProbe.GetLength(), 0, (sockaddr*)&dest, sizeof(dest));
	for (int i = 0; i < aLocalIps.GetSize(); i++)
	{
		IN_ADDR ifaddr;
		ifaddr.s_addr = htonl(aLocalIps[i]);
		::setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (const char*)&ifaddr, sizeof(ifaddr));
		::sendto(s, (LPCSTR)sProbe, sProbe.GetLength(), 0, (sockaddr*)&dest, sizeof(dest));
	}

	// Collect the answers
	const DWORD dwTimeoutMs = 2500;
	DWORD dwStart = ::GetTickCount();
	while (!sink.IsCancelled())
	{
		DWORD dwElapsed = ::GetTickCount() - dwStart;
		if (dwElapsed >= dwTimeoutMs)
			break;
		DWORD dwRemaining = dwTimeoutMs - dwElapsed;
		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(s, &rfds);
		timeval tv;
		tv.tv_sec = (long)(dwRemaining / 1000);
		tv.tv_usec = (long)((dwRemaining % 1000) * 1000);
		if (::select(0, &rfds, NULL, NULL, &tv) <= 0)
			break;
		char buf[16384];
		SOCKADDR_IN from;
		int nFromLen = sizeof(from);
		int nRead = ::recvfrom(s, buf, sizeof(buf) - 1, 0, (sockaddr*)&from, &nFromLen);
		if (nRead == SOCKET_ERROR)
		{
			if (::WSAGetLastError() == WSAECONNRESET)
				continue; // ICMP port unreachable of a previous probe
			break;
		}
		if (nRead <= 0)
			continue;
		CStringA sXml(buf, nRead);
		if (sXml.Find("ProbeMatch") < 0)
			continue;
		CString sHost(IpToString(ntohl(from.sin_addr.s_addr)));
		CString sName(GetScopeValue(sXml, "onvif://www.onvif.org/name/"));
		CString sHardware(GetScopeValue(sXml, "onvif://www.onvif.org/hardware/"));
		// Yoosee/Gwell cameras: the ONVIF service listens on port 5000
		// (http://ip:5000/onvif/device_service), the RTSP stream path is /onvif1
		BOOL bYoosee = FALSE;
		int nXAddrs = sXml.Find("XAddrs>");
		if (nXAddrs >= 0)
		{
			nXAddrs += 7;
			int nXAddrsEnd = sXml.Find('<', nXAddrs);
			if (nXAddrsEnd > nXAddrs && sXml.Mid(nXAddrs, nXAddrsEnd - nXAddrs).Find(":5000/onvif/device_service") >= 0)
				bYoosee = TRUE;
		}
		CString sNameLower(sName + sHardware);
		sNameLower.MakeLower();
		if (sNameLower.Find(_T("yoosee")) >= 0 || sNameLower.Find(_T("gwell")) >= 0)
			bYoosee = TRUE;
		CString sInfo(sName);
		if (!sHardware.IsEmpty())
			sInfo += (sInfo.IsEmpty() ? _T("") : _T(" / ")) + sHardware;
		if (sInfo.IsEmpty())
			sInfo = _T("Dispositivo ONVIF");
		if (bYoosee)
			sInfo = _T("Yoosee/Gwell, ") + sInfo;
		mapInfo.SetAt(sHost, sInfo);
	}
	::closesocket(s);
}


// Plain HTTP GET, returns the status code (0 on network error) and the first 8 KB of the answer
static int HttpGetSimple(const SOCKADDR_STORAGE& addr, int nAddrLen, int nPort, const CString& sHost, const CString& sPath, CStringA& sAnswer)
{
	sAnswer.Empty();
	SOCKET s = ConnectTimeout(addr, nAddrLen, nPort, 1500);
	if (s == INVALID_SOCKET)
		return 0;
	CStringA sRequest;
	sRequest.Format("GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: ContaCam\r\nConnection: close\r\n\r\n", (LPCSTR)CStringA(sPath), (LPCSTR)CStringA(sHost));
	int nCode = 0;
	if (::send(s, (LPCSTR)sRequest, sRequest.GetLength(), 0) > 0)
	{
		char buf[1024];
		while (sAnswer.GetLength() < 8192)
		{
			int nRead = ::recv(s, buf, sizeof(buf), 0);
			if (nRead <= 0)
				break;
			sAnswer += CStringA(buf, nRead);
		}
		if (sAnswer.Left(5) == "HTTP/")
		{
			int nSpace = sAnswer.Find(' ');
			if (nSpace > 0)
				nCode = atoi((LPCSTR)sAnswer.Mid(nSpace + 1));
		}
	}
	::closesocket(s);
	return nCode;
}

// HTTP motion jpeg / jpeg snapshots entries of the camera maker list that have a fixed path
// (the same base locations used when connecting)
struct CHttpMaker
{
	LPCTSTR m_sPath;
	int m_nMode;
	LPCTSTR m_sName;
};
static const CHttpMaker HTTP_MAKERS[] =
{
	{ _T("/axis-cgi/mjpg/video.cgi"),	CVideoDeviceDoc::AXIS_SP,		_T("Axis (HTTP motion jpeg)") },
	{ _T("/axis-cgi/jpg/image.cgi"),	CVideoDeviceDoc::AXIS_CP,		_T("Axis (HTTP jpeg snapshots)") },
	{ _T("/nphMotionJpeg"),				CVideoDeviceDoc::PANASONIC_SP,	_T("Panasonic (HTTP motion jpeg)") },
	{ _T("/SnapshotJPEG"),				CVideoDeviceDoc::PANASONIC_CP,	_T("Panasonic (HTTP jpeg snapshots)") },
	{ _T("/getimage"),					CVideoDeviceDoc::PIXORD_SP,		_T("Pixord (HTTP motion jpeg)") },
	{ _T("/images1"),					CVideoDeviceDoc::PIXORD_CP,		_T("Pixord (HTTP jpeg snapshots)") },
	{ _T("/mjpg/video.mjpg"),			CVideoDeviceDoc::EDIMAX_SP,		_T("Edimax (HTTP motion jpeg)") },
	{ _T("/jpg/image.jpg"),				CVideoDeviceDoc::EDIMAX_CP,		_T("Edimax (HTTP jpeg snapshots)") },
	{ _T("/video.mjpg"),				CVideoDeviceDoc::TPLINK_SP,		_T("TP-Link (HTTP motion jpeg)") },
	{ _T("/videostream.cgi"),			CVideoDeviceDoc::FOSCAM_SP,		_T("Foscam (HTTP motion jpeg)") },
	{ _T("/snapshot.cgi"),				CVideoDeviceDoc::FOSCAM_CP,		_T("Foscam (HTTP jpeg snapshots)") },
	{ _T("/video/force"),				CVideoDeviceDoc::DROIDCAM_SP,	_T("DroidCam (HTTP motion jpeg)") }
	, { _T("/videostream.cgi"), CVideoDeviceDoc::GENERIC_SP, _T("Gen\u00e9rico (HTTP MJPEG)") }
	, { _T("/video.cgi"), CVideoDeviceDoc::GENERIC_SP, _T("Gen\u00e9rico (HTTP MJPEG)") }
	, { _T("/mjpeg.cgi"), CVideoDeviceDoc::GENERIC_SP, _T("Gen\u00e9rico (HTTP MJPEG)") }
	, { _T("/cgi/mjpg/mjpeg.cgi"), CVideoDeviceDoc::GENERIC_SP, _T("Gen\u00e9rico (HTTP MJPEG)") }
	, { _T("/video.mjpg"), CVideoDeviceDoc::GENERIC_SP, _T("Gen\u00e9rico (HTTP MJPEG)") }
	, { _T("/cgi-bin/mjpg/video.cgi"), CVideoDeviceDoc::GENERIC_SP, _T("Gen\u00e9rico (HTTP MJPEG)") }
	, { _T("/mjpeg"), CVideoDeviceDoc::GENERIC_SP, _T("Gen\u00e9rico (HTTP MJPEG)") }
	, { _T("/video/mjpg.cgi"), CVideoDeviceDoc::GENERIC_SP, _T("Gen\u00e9rico (HTTP MJPEG)") }
	, { _T("/mjpegStreamer.cgi"), CVideoDeviceDoc::GENERIC_SP, _T("Gen\u00e9rico (HTTP MJPEG)") }
	, { _T("/snapshot.jpg"), CVideoDeviceDoc::GENERIC_CP, _T("Gen\u00e9rico (snapshot JPEG)") }
	, { _T("/image.jpg"), CVideoDeviceDoc::GENERIC_CP, _T("Gen\u00e9rico (snapshot JPEG)") }
	, { _T("/IMAGE.JPG"), CVideoDeviceDoc::GENERIC_CP, _T("Gen\u00e9rico (snapshot JPEG)") }
	, { _T("/cgi-bin/snapshot.cgi"), CVideoDeviceDoc::GENERIC_CP, _T("Gen\u00e9rico (snapshot JPEG)") }
	, { _T("/Jpeg/CamImg.jpg"), CVideoDeviceDoc::GENERIC_CP, _T("Gen\u00e9rico (snapshot JPEG)") }

};
static const int HTTP_MAKERS_COUNT = sizeof(HTTP_MAKERS) / sizeof(HTTP_MAKERS[0]);

// Plain HTTP GET with optional Basic login: TRUE if the answer is 200 with a jpeg image or a motion jpeg stream
static BOOL HttpProbeImage(const SOCKADDR_STORAGE& addr, int nAddrLen, int nPort, const CString& sHost, const CString& sPath, const CString& sUser, const CString& sPass)
{
	SOCKET s = ConnectTimeout(addr, nAddrLen, nPort, 1500);
	if (s == INVALID_SOCKET) return FALSE;
	CStringA sAuth;
	if (!sUser.IsEmpty()) sAuth = "Authorization: Basic " + Base64Encode(CStringA(sUser) + ":" + CStringA(sPass)) + "\r\n";
	CStringA sRequest;
	sRequest.Format("GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: ContaCam\r\n%sConnection: close\r\n\r\n", (LPCSTR)CStringA(sPath), (LPCSTR)CStringA(sHost), (LPCSTR)sAuth);
	BOOL bRet = FALSE;
	DWORD dwTimeoutMs = 1200;
	::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&dwTimeoutMs, sizeof(dwTimeoutMs));
	if (::send(s, (LPCSTR)sRequest, sRequest.GetLength(), 0) > 0)
	{
		CStringA sAnswer;
		char buf[1024];
		for (int nTotal = 0; nTotal < 8192; )
		{
			int nRead = ::recv(s, buf, sizeof(buf), 0);
			if (nRead <= 0) break;
			sAnswer.Append(buf, nRead); nTotal += nRead;
			int nHeaderEnd = sAnswer.Find("\r\n\r\n");
			if (nHeaderEnd >= 0)
			{
				CStringA sHeader(sAnswer.Left(nHeaderEnd)); sHeader.MakeLower();
				CStringA sBody(sAnswer.Mid(nHeaderEnd + 4));
				BOOL bHttpOk = (sHeader.Left(5) == "http/" && sHeader.Find(" 200") >= 0 && sHeader.Find(" 200") < 16);
				BOOL bImageType = (sHeader.Find("image/jpeg") >= 0 || sHeader.Find("multipart/x-mixed-replace") >= 0);
				BOOL bJpegFrame = FALSE;
				for (int i = 0; i + 1 < sBody.GetLength(); ++i)
					if ((BYTE)sBody[i] == 0xFF && (BYTE)sBody[i + 1] == 0xD8) { bJpegFrame = TRUE; break; }
				if (bHttpOk && bImageType && bJpegFrame) { bRet = TRUE; break; }
				if (!bHttpOk || !bImageType) break;
			}
		}
	}
	::closesocket(s);
	return bRet;
}

// ESP32-CAM running the esp32-cam-webserver firmware (or the Espressif CameraWebServer example):
// - web interface and JPEG snapshot (/capture) on port 80
// - motion jpeg stream on port 81 (the exact address is reported as stream_url by /status)
// - only one client at a time can watch the stream
static BOOL DetectEsp32Cam(const SOCKADDR_STORAGE& addr, int nAddrLen, const CString& sHost, CFoundCamera& cam)
{
	CStringA sAnswer;
	if (HttpGetSimple(addr, nAddrLen, 80, sHost, _T("/status"), sAnswer) != 200)
		return FALSE;
	int nBody = sAnswer.Find("\r\n\r\n");
	if (nBody < 0)
		return FALSE;
	CStringA sJson(sAnswer.Mid(nBody + 4));
	if (sJson.Find("\"framesize\"") < 0 ||
		(sJson.Find("\"stream_url\"") < 0 && sJson.Find("\"cam_name\"") < 0 && sJson.Find("\"xclk\"") < 0))
		return FALSE;

	// Stream port, default 81
	int nStreamPort = 81;
	CStringA sStreamUrl;
	int nPos = sJson.Find("\"stream_url\"");
	if (nPos >= 0)
	{
		int nQuote1 = sJson.Find('"', nPos + 12);
		int nQuote2 = (nQuote1 >= 0) ? sJson.Find('"', nQuote1 + 1) : -1;
		if (nQuote1 >= 0 && nQuote2 > nQuote1)
			sStreamUrl = sJson.Mid(nQuote1 + 1, nQuote2 - nQuote1 - 1);
	}
	BOOL bUrlOk = FALSE;
	if (sStreamUrl.Left(7) == "http://")
	{
		CString sSplitHost;
		CString sSplitLocation;
		CString sSplitUser;
		CString sSplitPass;
		BOOL bRtsp;
		int nSplitPort;
		if (CHostPortDlg::SplitStreamUrl(CString(sStreamUrl), bRtsp, sSplitUser, sSplitPass, sSplitHost, nSplitPort, sSplitLocation))
		{
			nStreamPort = nSplitPort;
			bUrlOk = TRUE;
		}
	}
	CString sName;
	nPos = sJson.Find("\"cam_name\"");
	if (nPos >= 0)
	{
		int nQuote1 = sJson.Find('"', nPos + 10);
		int nQuote2 = (nQuote1 >= 0) ? sJson.Find('"', nQuote1 + 1) : -1;
		if (nQuote1 >= 0 && nQuote2 > nQuote1)
			sName = CString(sJson.Mid(nQuote1 + 1, nQuote2 - nQuote1 - 1));
	}

	// The firmware serves the raw stream on the root of the stream port, the Espressif example on /stream
	CString sUrl;
	CString sStreamPath(_T("/"));
	if (!bUrlOk)
		sStreamPath = _T("/stream");
	sUrl.Format(_T("http://%s:%d%s"), sHost, nStreamPort, sStreamPath);
	cam.m_sHost = sHost;
	cam.m_nPort = nStreamPort;
	cam.m_sUrl = sUrl;
	cam.m_sType = _T("ESP32-CAM");
	cam.m_sInfo = (sName.IsEmpty() ? CString() : sName + _T(", ")) + _T("HTTP motion jpeg, um espectador por vez, snapshot: /capture");
	return TRUE;
}

/////////////////////////////////////////////////////////////////////////////
// CCameraScanner

void CCameraScanner::ScanLan(	CScanSink& sink,
								const CStringArray& saExcludeHosts,
								const CString& sUser,
								const CString& sPass,
								const CString& sStartHost)
{
	// Local subnets
	CArray<DWORD, DWORD> aLocalIps;
	CArray<DWORD, DWORD> aLocalMasks;
	GetLocalIpv4(aLocalIps, aLocalMasks);
	if (aLocalIps.GetSize() == 0)
	{
		sink.OnStatus(_T("Nenhuma conex\u00e3o de rede ativa encontrada."));
		return;
	}

	// Hosts to scan
	CArray<DWORD, DWORD> aHosts;
	CMap<DWORD, DWORD, BYTE, BYTE> mapSeen;
	int i;
	for (i = 0; i < aLocalIps.GetSize(); i++)
		mapSeen.SetAt(aLocalIps[i], 1); // do not scan ourselves
	for (i = 0; i < aLocalIps.GetSize(); i++)
	{
		DWORD dwMask = aLocalMasks[i];
		if (dwMask < 0xFFFFFC00)
			dwMask = 0xFFFFFF00; // do not scan more than 1022 hosts per subnet
		DWORD dwNet = aLocalIps[i] & dwMask;
		DWORD dwFirst = dwNet + 1;
		DWORD dwLast = (dwNet | ~dwMask) - 1;
		for (DWORD dwIp = dwFirst; dwIp <= dwLast && dwIp >= dwFirst; dwIp++)
		{
			BYTE byDummy;
			if (!mapSeen.Lookup(dwIp, byDummy))
			{
				mapSeen.SetAt(dwIp, 1);
				aHosts.Add(dwIp);
			}
		}
	}

	// IP given by the user: its /24 subnet is swept too (it may not be one of the local
	// subnets) and the sweep starts at that address, for example 192.168.1.2 finds 192.168.1.3
	DWORD dwStartIp = 0;
	if (!sStartHost.IsEmpty())
	{
		unsigned long ulAddr = ::inet_addr(CStringA(sStartHost));
		if (ulAddr != INADDR_NONE && ulAddr != 0)
		{
			dwStartIp = ntohl(ulAddr);
			DWORD dwNet = dwStartIp & 0xFFFFFF00;
			for (DWORD dwIp = dwNet + 1; dwIp < dwNet + 255; dwIp++)
			{
				BYTE byDummy;
				if (!mapSeen.Lookup(dwIp, byDummy))
				{
					mapSeen.SetAt(dwIp, 1);
					aHosts.Add(dwIp);
				}
			}
			// Rotate the list so that the sweep starts after the given address
			int nFirst = -1;
			for (i = 0; i < aHosts.GetSize() && nFirst < 0; i++)
			{
				if ((aHosts[i] & 0xFFFFFF00) == dwNet && aHosts[i] > dwStartIp)
					nFirst = i;
			}
			if (nFirst > 0)
			{
				CArray<DWORD, DWORD> aRotated;
				for (i = nFirst; i < aHosts.GetSize(); i++)
					aRotated.Add(aHosts[i]);
				for (i = 0; i < nFirst; i++)
					aRotated.Add(aHosts[i]);
				aHosts.Copy(aRotated);
			}
		}
	}

	// ONVIF discovery
	CMapStringToString mapOnvif;
	sink.OnStatus(_T("Procurando c\u00e2meras ONVIF..."));
	WsDiscovery(sink, aLocalIps, mapOnvif);
	if (sink.IsCancelled())
		return;

	// Scan the RTSP ports of all hosts in batches of 60 non blocking connections (FD_SETSIZE is 64)
	const int nHostCount = (int)aHosts.GetSize();
	const int nTotal = nHostCount * LAN_PORTS_COUNT;
	const int BATCH = 60;
	CArray<DWORD, DWORD> aOpenMask; // bit mask of the open ports of each host
	aOpenMask.SetSize(nHostCount);
	for (i = 0; i < nHostCount; i++)
		aOpenMask[i] = 0;
	for (int nStart = 0; nStart < nTotal; nStart += BATCH)
	{
		if (sink.IsCancelled())
			return;
		CString sStatus;
		sStatus.Format(_T("Varrendo a rede em busca de portas RTSP... %d%%"), nStart * 100 / nTotal);
		sink.OnStatus(sStatus);

		int nCount = (nTotal - nStart < BATCH) ? (nTotal - nStart) : BATCH;
		SOCKET sockets[BATCH];
		BOOL bPending[BATCH];
		int nPending = 0;
		int k;
		for (k = 0; k < nCount; k++)
		{
			int nHost = (nStart + k) / LAN_PORTS_COUNT;
			int nPortIdx = (nStart + k) % LAN_PORTS_COUNT;
			sockets[k] = INVALID_SOCKET;
			bPending[k] = FALSE;
			SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (s == INVALID_SOCKET)
				continue;
			u_long ulNonBlocking = 1;
			::ioctlsocket(s, FIONBIO, &ulNonBlocking);
			SOCKADDR_IN a;
			memset(&a, 0, sizeof(a));
			a.sin_family = AF_INET;
			a.sin_addr.s_addr = htonl(aHosts[nHost]);
			a.sin_port = htons((u_short)LAN_PORTS[nPortIdx]);
			if (::connect(s, (sockaddr*)&a, sizeof(a)) == 0)
			{
				sockets[k] = s;
				aOpenMask[nHost] = aOpenMask[nHost] | (1 << nPortIdx);
			}
			else if (::WSAGetLastError() == WSAEWOULDBLOCK)
			{
				sockets[k] = s;
				bPending[k] = TRUE;
				nPending++;
			}
			else
				::closesocket(s);
		}
		const DWORD dwBatchTimeoutMs = 450;
		DWORD dwBatchStart = ::GetTickCount();
		while (nPending > 0)
		{
			DWORD dwElapsed = ::GetTickCount() - dwBatchStart;
			if (dwElapsed >= dwBatchTimeoutMs)
				break;
			DWORD dwRemaining = dwBatchTimeoutMs - dwElapsed;
			fd_set wfds;
			fd_set efds;
			FD_ZERO(&wfds);
			FD_ZERO(&efds);
			for (k = 0; k < nCount; k++)
			{
				if (bPending[k])
				{
					FD_SET(sockets[k], &wfds);
					FD_SET(sockets[k], &efds);
				}
			}
			timeval tv;
			tv.tv_sec = (long)(dwRemaining / 1000);
			tv.tv_usec = (long)((dwRemaining % 1000) * 1000);
			if (::select(0, NULL, &wfds, &efds, &tv) <= 0)
				break;
			for (k = 0; k < nCount; k++)
			{
				if (bPending[k])
				{
					if (FD_ISSET(sockets[k], &wfds))
					{
						int nHost = (nStart + k) / LAN_PORTS_COUNT;
						int nPortIdx = (nStart + k) % LAN_PORTS_COUNT;
						aOpenMask[nHost] = aOpenMask[nHost] | (1 << nPortIdx);
						bPending[k] = FALSE;
						nPending--;
					}
					else if (FD_ISSET(sockets[k], &efds))
					{
						bPending[k] = FALSE;
						nPending--;
					}
				}
			}
		}
		for (k = 0; k < nCount; k++)
		{
			if (sockets[k] != INVALID_SOCKET)
				::closesocket(sockets[k]);
		}
		if (sink.GetBatchDelayMs() > 0)
			::Sleep(sink.GetBatchDelayMs());
	}

	// Check which protocol the open ports speak and look for the stream path
	int nFound = 0;
	for (int nHost = 0; nHost < nHostCount; nHost++)
	{
		if (sink.IsCancelled())
			return;
		if (aOpenMask[nHost] == 0)
			continue;
		CString sHost(IpToString(aHosts[nHost]));
		if (IsExcluded(saExcludeHosts, sHost))
			continue;
		SOCKADDR_STORAGE addr;
		memset(&addr, 0, sizeof(addr));
		((SOCKADDR_IN*)&addr)->sin_family = AF_INET;
		((SOCKADDR_IN*)&addr)->sin_addr.s_addr = htonl(aHosts[nHost]);
		int nAddrLen = (int)sizeof(SOCKADDR_IN);
		CStringA sHostA(sHost);

		// ESP32-CAM: web interface on port 80 and motion jpeg stream on port 81
		if ((aOpenMask[nHost] & (1 << LAN_PORT_IDX_HTTP)) != 0 && (aOpenMask[nHost] & (1 << LAN_PORT_IDX_STREAM)) != 0)
		{
			CFoundCamera esp32cam;
			if (DetectEsp32Cam(addr, nAddrLen, sHost, esp32cam))
			{
				sink.OnFound(esp32cam);
				nFound++;
				continue;
			}
		}

		// Every open port that speaks RTSP is tried: when the stream path is not found
		// on the first one (554) the next ones (10554, 8554, ...) are tried
		CArray<int, int> aRtspPorts;
		for (int p = 0; p < LAN_RTSP_PORTS_COUNT; p++)
		{
			if ((aOpenMask[nHost] & (1 << p)) && ProbeTcpPort(addr, nAddrLen, LAN_PORTS[p], sHostA) == 1)
				aRtspPorts.Add(LAN_PORTS[p]);
		}
		if (aRtspPorts.GetSize() == 0)
			continue;

		CFoundCamera cam;
		cam.m_sHost = sHost;
		cam.m_nPort = aRtspPorts[0];
		cam.m_sType = _T("RTSP");
		CString sOnvifInfo;
		if (mapOnvif.Lookup(sHost, sOnvifInfo))
		{
			cam.m_sType = _T("RTSP + ONVIF");
			cam.m_sInfo = sOnvifInfo;
			mapOnvif.RemoveKey(sHost);
		}

		CString sStatus;
		sStatus.Format(_T("C\u00e2mera encontrada em %s, procurando o caminho do stream..."), sHost);
		sink.OnStatus(sStatus);
		CString sPath;
		int nRes = 0;
		for (int p = 0; p < aRtspPorts.GetSize(); p++)
		{
			nRes = FindRtspPath(addr, nAddrLen, sHost, aRtspPorts[p], sUser, sPass, cam.m_sInfo, sink, sPath);
			if (nRes != 0)
			{
				cam.m_nPort = aRtspPorts[p];
				break;
			}
		}
		CString sNote;
		if (nRes == 1 || nRes == 2)
		{
			int nDummyPort;
			int nDummyMode;
			CHostPortDlg::MakeUrl(sHost, cam.m_nPort, sPath, CVideoDeviceDoc::URL_RTSP, cam.m_sUrl, nDummyPort, nDummyMode);
			cam.m_nMode = ModeFromRtspPath(sPath, &cam.m_sMaker);
			sNote = _T("caminho ") + sPath;
			if (nRes == 2)
				sNote += _T(" (a c\u00e2mera responde a qualquer caminho, stream principal estimado)");
			if (!cam.m_sMaker.IsEmpty())
				sNote += _T(", fabricante: ") + cam.m_sMaker;
		}
		else if (nRes < 0)
		{
			sNote = sUser.IsEmpty() ? _T("login necess\u00e1rio") : _T("login recusado");
			if (cam.m_sInfo.Find(_T("Yoosee")) >= 0)
				sNote += _T(" (Yoosee: usu\u00e1rio admin e a senha RTSP definida no app Yoosee)");
		}
		else
			sNote = _T("caminho do stream desconhecido, escolha o fabricante da c\u00e2mera");
		if (cam.m_sInfo.IsEmpty())
		{
			CString sServer(RtspServerHeader(addr, nAddrLen, sHost, cam.m_nPort));
			if (!sServer.IsEmpty())
				cam.m_sInfo = sServer;
		}
		if (!cam.m_sInfo.IsEmpty())
			cam.m_sInfo += _T(", ");
		cam.m_sInfo += sNote;
		sink.OnFound(cam);
		nFound++;
	}

	// ONVIF cameras that do not listen on one of the scanned RTSP ports
	POSITION pos = mapOnvif.GetStartPosition();
	while (pos)
	{
		CString sHost;
		CString sInfo;
		mapOnvif.GetNextAssoc(pos, sHost, sInfo);
		if (IsExcluded(saExcludeHosts, sHost))
			continue;
		CFoundCamera cam;
		cam.m_sHost = sHost;
		cam.m_nPort = RTSP_DEFAULT_PORT;
		cam.m_sType = _T("ONVIF");
		cam.m_sInfo = sInfo + _T(", porta RTSP n\u00e3o detectada");
		if (sInfo.Find(_T("Yoosee")) >= 0)
			cam.m_sInfo += _T(" (Yoosee: ative o RTSP no app Yoosee)");
		sink.OnFound(cam);
		nFound++;
	}

	CString sDone;
	sDone.Format(_T("Varredura da rede conclu\u00edda: %d c\u00e2mera(s) encontrada(s)."), nFound);
	sink.OnStatus(sDone);
}

// Maker from the text a device gives about itself (HTTP Server header / page title, UPnP SERVER)
static CString BrandFromBanner(const CStringA& sText)
{
	static const struct { const char* pszKey; const char* pszBrand; } BRANDS[] =
	{
		{ "hikvision", "Hikvision" }, { "dnvrs-webs", "Hikvision" }, { "app-webs", "Hikvision" },
		{ "dahua", "Dahua" }, { "intelbras", "Intelbras" }, { "amcrest", "Amcrest" },
		{ "axis", "Axis" }, { "foscam", "Foscam" }, { "reolink", "Reolink" },
		{ "tp-link", "TP-Link / Tapo" }, { "tapo", "TP-Link / Tapo" }, { "vivotek", "Vivotek" },
		{ "uniview", "Uniview" }, { "yoosee", "Yoosee/Gwell" }, { "gwell", "Yoosee/Gwell" },
		{ "sony", "Sony" }, { "panasonic", "Panasonic" }, { "samsung", "Samsung / Hanwha" }, { "hanwha", "Samsung / Hanwha" },
		{ "bosch", "Bosch" }, { "avtech", "AVTech" }, { "geovision", "GeoVision" }, { "tiandy", "Tiandy" },
		{ "uc-httpd", "Xiongmai (XMeye)" }, { "xmeye", "Xiongmai (XMeye)" }, { "jaws", "Xiongmai (XMeye)" },
		{ "goahead", "generica (GoAhead)" }, { "ip camera", "camera IP generica" },
		{ "ipcam", "camera IP generica" }, { "netcam", "camera IP generica" }, { "dvr", "DVR/NVR" }, { "nvr", "DVR/NVR" }
	};
	CStringA sLower(sText);
	sLower.MakeLower();
	for (int i = 0; i < (int)(sizeof(BRANDS) / sizeof(BRANDS[0])); i++)
	{
		if (sLower.Find(BRANDS[i].pszKey) >= 0)
			return CString(BRANDS[i].pszBrand);
	}
	return CString();
}

// Value of a header line (e.g. "server") of an HTTP / SSDP message
static CStringA GetHeaderValue(const CStringA& sMsg, const char* pszName)
{
	CStringA sLower(sMsg);
	sLower.MakeLower();
	CStringA sKey;
	sKey.Format("\r\n%s:", pszName);
	int nPos = sLower.Find(sKey);
	if (nPos < 0)
		return CStringA();
	int nStart = nPos + sKey.GetLength();
	int nEnd = sMsg.Find("\r\n", nStart);
	CStringA sValue(sMsg.Mid(nStart, (nEnd >= 0 ? nEnd : sMsg.GetLength()) - nStart));
	sValue.Trim();
	return sValue;
}

// Web page of the camera: Server header and title tell the maker when RTSP does not
static CString WebFingerprint(const SOCKADDR_STORAGE& addr, int nAddrLen, const CString& sHost, int nPort, CString& sBrand)
{
	CStringA sAnswer;
	if (HttpGetSimple(addr, nAddrLen, nPort, sHost, _T("/"), sAnswer) <= 0)
		return CString();
	CStringA sServer(GetHeaderValue(sAnswer, "server"));
	CStringA sTitle;
	CStringA sLowerAnswer(sAnswer);
	sLowerAnswer.MakeLower();
	int nT1 = sLowerAnswer.Find("<title>");
	int nT2 = (nT1 >= 0) ? sLowerAnswer.Find("</title>", nT1) : -1;
	if (nT1 >= 0 && nT2 > nT1 && nT2 - nT1 < 120)
	{
		sTitle = sAnswer.Mid(nT1 + 7, nT2 - nT1 - 7);
		sTitle.Trim();
	}
	sBrand = BrandFromBanner(sServer + " " + sTitle);
	CString sInfo;
	if (!sServer.IsEmpty())
		sInfo = _T("servidor web: ") + CString(sServer);
	if (!sTitle.IsEmpty())
		sInfo += (sInfo.IsEmpty() ? _T("") : _T(", ")) + CString(_T("p\u00e1gina: ")) + CString(sTitle);
	return sInfo;
}

// SSDP/UPnP (UDP 1900) and mDNS (UDP 5353, _rtsp._tcp and _onvif._tcp): devices of the local network
// announce themselves. mapInfo: host -> text. Only devices that look like cameras are kept.
static void UdpDiscovery(CScanSink& sink, CMapStringToString& mapInfo)
{
	CArray<DWORD, DWORD> aIps;
	CArray<DWORD, DWORD> aMasks;
	GetLocalIpv4(aIps, aMasks);
	if (aIps.GetSize() == 0)
		return;
	SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s == INVALID_SOCKET)
		return;
	SOCKADDR_IN local;
	memset(&local, 0, sizeof(local));
	local.sin_family = AF_INET;
	local.sin_addr.s_addr = htonl(INADDR_ANY);
	::bind(s, (sockaddr*)&local, sizeof(local));
	int nTtl = 2;
	::setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&nTtl, sizeof(nTtl));

	static const char SSDP[] =	"M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
								"MAN: \"ssdp:discover\"\r\nMX: 1\r\nST: upnp:rootdevice\r\n\r\n";
	// mDNS query, "QU" bit set so the answer comes back by unicast
	static const char MDNS_RTSP[] =		"\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00"
										"\x05_rtsp\x04_tcp\x05local\x00\x00\x0c\x80\x01";
	static const char MDNS_ONVIF[] =	"\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00"
										"\x06_onvif\x04_tcp\x05local\x00\x00\x0c\x80\x01";
	SOCKADDR_IN ssdp, mdns;
	memset(&ssdp, 0, sizeof(ssdp));
	ssdp.sin_family = AF_INET;
	ssdp.sin_port = htons(1900);
	ssdp.sin_addr.s_addr = inet_addr("239.255.255.250");
	mdns = ssdp;
	mdns.sin_port = htons(5353);
	mdns.sin_addr.s_addr = inet_addr("224.0.0.251");
	for (int i = 0; i < aIps.GetSize(); i++)
	{
		IN_ADDR ifc;
		ifc.s_addr = htonl(aIps[i]);
		::setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (const char*)&ifc, sizeof(ifc));
		::sendto(s, SSDP, (int)strlen(SSDP), 0, (sockaddr*)&ssdp, sizeof(ssdp));
		::sendto(s, MDNS_RTSP, (int)sizeof(MDNS_RTSP) - 1, 0, (sockaddr*)&mdns, sizeof(mdns));
		::sendto(s, MDNS_ONVIF, (int)sizeof(MDNS_ONVIF) - 1, 0, (sockaddr*)&mdns, sizeof(mdns));
	}

	DWORD dwStart = ::GetTickCount();
	while (!sink.IsCancelled())
	{
		DWORD dwElapsed = ::GetTickCount() - dwStart;
		if (dwElapsed >= 2000)
			break;
		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(s, &rfds);
		timeval tv;
		tv.tv_sec = 0;
		tv.tv_usec = (long)((2000 - dwElapsed) * 1000);
		if (::select(0, &rfds, NULL, NULL, &tv) <= 0)
			break;
		char buf[2048];
		SOCKADDR_IN from;
		int nFromLen = sizeof(from);
		int nRead = ::recvfrom(s, buf, sizeof(buf) - 1, 0, (sockaddr*)&from, &nFromLen);
		if (nRead <= 0)
			continue;
		CString sHost(IpToString(ntohl(from.sin_addr.s_addr)));
		CStringA sMsg(buf, nRead);
		CString sNew;
		if (sMsg.Left(5) == "HTTP/")
		{
			// UPnP: keep only what looks like a camera
			CStringA sServer(GetHeaderValue(sMsg, "server"));
			CString sBrand(BrandFromBanner(sServer));
			if (!sBrand.IsEmpty() && sBrand != _T("DVR/NVR"))
				sNew = _T("UPnP: ") + CString(sServer);
		}
		else if (nRead > 12 && (((BYTE)buf[2]) & 0x80)) // mDNS answer
		{
			// printable name of the service (e.g. "camera-sala._rtsp._tcp.local")
			CString sName;
			for (int k = 12; k < nRead && k < 120; k++)
			{
				BYTE b = (BYTE)buf[k];
				sName += (b >= 32 && b < 127) ? (TCHAR)b : (TCHAR)' ';
			}
			if (sName.Find(_T("_rtsp")) >= 0 || sName.Find(_T("_onvif")) >= 0)
				sNew = _T("mDNS (_rtsp/_onvif)");
		}
		if (!sNew.IsEmpty())
		{
			CString sOld;
			if (mapInfo.Lookup(sHost, sOld))
			{
				if (sOld.Find(sNew) < 0)
					mapInfo[sHost] = sOld + _T(", ") + sNew;
			}
			else
				mapInfo[sHost] = sNew;
		}
	}
	::closesocket(s);
}

void CCameraScanner::ScanRange(	CScanSink& sink,
								DWORD dwFirstIp,
								DWORD dwLastIp,
								const CArray<int, int>& aPorts,
								int nMakerMode,
								const CString& sMakerName,
								const CString& sUser,
								const CString& sPass,
									const CArray<int, int>* paMakerModes,
									const CStringArray* psaMakerNames)
{
	CArray<DWORD, DWORD> aHosts;
	for (DWORD dwIp = dwFirstIp; dwIp <= dwLastIp && dwIp >= dwFirstIp && aHosts.GetSize() < 65536; dwIp++)
	{
		aHosts.Add(dwIp);
	}
	const int nHostCount = (int)aHosts.GetSize();
	const int nPortCount = (int)aPorts.GetSize();
	if (nHostCount == 0 || nPortCount == 0 || nPortCount > 32)
	{
		sink.OnStatus(_T("Informe o intervalo de IPs e as portas."));
		return;
	}

	// Open ports of all hosts, in batches of 60 non blocking connections (FD_SETSIZE is 64)
	const int nTotal = nHostCount * nPortCount;
	const int BATCH = 60;
	CArray<DWORD, DWORD> aOpenMask;
	aOpenMask.SetSize(nHostCount);
	int i;
	for (i = 0; i < nHostCount; i++)
		aOpenMask[i] = 0;
	for (int nStart = 0; nStart < nTotal; nStart += BATCH)
	{
		if (sink.IsCancelled())
			return;
		CString sStatus;
		sStatus.Format(_T("Varrendo portas... %d%%"), nStart * 100 / nTotal);
		sink.OnStatus(sStatus);

		int nCount = (nTotal - nStart < BATCH) ? (nTotal - nStart) : BATCH;
		SOCKET sockets[BATCH];
		BOOL bPending[BATCH];
		int nPending = 0;
		int k;
		for (k = 0; k < nCount; k++)
		{
			int nHost = (nStart + k) / nPortCount;
			int nPortIdx = (nStart + k) % nPortCount;
			sockets[k] = INVALID_SOCKET;
			bPending[k] = FALSE;
			SOCKET sk = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (sk == INVALID_SOCKET)
				continue;
			u_long ulNonBlocking = 1;
			::ioctlsocket(sk, FIONBIO, &ulNonBlocking);
			SOCKADDR_IN a;
			memset(&a, 0, sizeof(a));
			a.sin_family = AF_INET;
			a.sin_addr.s_addr = htonl(aHosts[nHost]);
			a.sin_port = htons((u_short)aPorts[nPortIdx]);
			if (::connect(sk, (sockaddr*)&a, sizeof(a)) == 0)
			{
				sockets[k] = sk;
				aOpenMask[nHost] = aOpenMask[nHost] | ((DWORD)1 << nPortIdx);
			}
			else if (::WSAGetLastError() == WSAEWOULDBLOCK)
			{
				sockets[k] = sk;
				bPending[k] = TRUE;
				nPending++;
			}
			else
				::closesocket(sk);
		}
		const DWORD dwBatchTimeoutMs = 450;
		DWORD dwBatchStart = ::GetTickCount();
		while (nPending > 0)
		{
			DWORD dwElapsed = ::GetTickCount() - dwBatchStart;
			if (dwElapsed >= dwBatchTimeoutMs)
				break;
			DWORD dwRemaining = dwBatchTimeoutMs - dwElapsed;
			fd_set wfds;
			fd_set efds;
			FD_ZERO(&wfds);
			FD_ZERO(&efds);
			for (k = 0; k < nCount; k++)
			{
				if (bPending[k])
				{
					FD_SET(sockets[k], &wfds);
					FD_SET(sockets[k], &efds);
				}
			}
			timeval tv;
			tv.tv_sec = (long)(dwRemaining / 1000);
			tv.tv_usec = (long)((dwRemaining % 1000) * 1000);
			if (::select(0, NULL, &wfds, &efds, &tv) <= 0)
				break;
			for (k = 0; k < nCount; k++)
			{
				if (bPending[k])
				{
					if (FD_ISSET(sockets[k], &wfds))
					{
						int nHost = (nStart + k) / nPortCount;
						int nPortIdx = (nStart + k) % nPortCount;
						aOpenMask[nHost] = aOpenMask[nHost] | ((DWORD)1 << nPortIdx);
						bPending[k] = FALSE;
						nPending--;
					}
					else if (FD_ISSET(sockets[k], &efds))
					{
						bPending[k] = FALSE;
						nPending--;
					}
				}
			}
		}
		for (k = 0; k < nCount; k++)
		{
			if (sockets[k] != INVALID_SOCKET)
				::closesocket(sockets[k]);
		}
		if (sink.GetBatchDelayMs() > 0)
			::Sleep(sink.GetBatchDelayMs());
	}

	// With a single address (camera Spy) tell which ports are open
	if (nHostCount == 1)
	{
		CString sOpen;
		for (int p = 0; p < nPortCount; p++)
		{
			if (aOpenMask[0] & ((DWORD)1 << p))
			{
				CString sPort;
				sPort.Format(_T(" %d"), aPorts[p]);
				sOpen += sPort;
			}
		}
		sink.OnStatus(sOpen.IsEmpty() ? CString(_T("Nenhuma das portas testadas est\u00e1 aberta")) : _T("Portas abertas:") + sOpen);
	}

	// Cameras announcing themselves (UPnP, mDNS)
	CMapStringToString mapNet;
	sink.OnStatus(_T("Procurando an\u00fancios UPnP e mDNS..."));
	UdpDiscovery(sink, mapNet);
	CMapStringToString mapReported;

	// On each host with open ports use the first port (in the given order) that works
	int nFound = 0;
	for (int nHost = 0; nHost < nHostCount; nHost++)
	{
		if (sink.IsCancelled())
			return;
		if (aOpenMask[nHost] == 0)
			continue;
		CString sHost(IpToString(aHosts[nHost]));
		SOCKADDR_STORAGE addr;
		memset(&addr, 0, sizeof(addr));
		((SOCKADDR_IN*)&addr)->sin_family = AF_INET;
		((SOCKADDR_IN*)&addr)->sin_addr.s_addr = htonl(aHosts[nHost]);
		int nAddrLen = (int)sizeof(SOCKADDR_IN);
		CStringA sHostA(sHost);
		for (int p = 0; p < nPortCount; p++)
		{
			if (!(aOpenMask[nHost] & ((DWORD)1 << p)))
				continue;
			int nPort = aPorts[p];
			int nProto = ProbeTcpPort(addr, nAddrLen, nPort, sHostA);
			if (nHostCount == 1)
			{
				CString sProto;
				sProto.Format(_T("Porta %d: %s"), nPort,	nProto == 1 ? _T("RTSP") :
															nProto == 2 ? _T("HTTP") :
															nProto == 0 ? _T("aberta, servi\u00e7o n\u00e3o identificado") : _T("sem resposta de v\u00eddeo"));
				sink.OnStatus(sProto);
			}
			if (nProto == 2)
			{
				// HTTP port: alternate through the motion jpeg / snapshots entries of the camera maker list
				CString sStatus;
				sStatus.Format(_T("Testando fabricantes HTTP em %s:%d..."), sHost, nPort);
				sink.OnStatus(sStatus);
				BOOL bHttpFound = FALSE;
				for (int m = 0; m < HTTP_MAKERS_COUNT; m++)
				{
					if (sink.IsCancelled()) return;
					BOOL bModeSelected = (paMakerModes == NULL || paMakerModes->GetSize() == 0);
					for (int mi = 0; !bModeSelected && mi < paMakerModes->GetSize(); ++mi)
						if ((*paMakerModes)[mi] == HTTP_MAKERS[m].m_nMode) bModeSelected = TRUE;
					if (!bModeSelected) continue;
					if (nHostCount == 1)
					{
						CString sTest;
						sTest.Format(_T("HTTP porta %d: testando %s (%s)"), nPort, HTTP_MAKERS[m].m_sName, HTTP_MAKERS[m].m_sPath);
						sink.OnStatus(sTest);
					}
					if (HttpProbeImage(addr, nAddrLen, nPort, sHost, HTTP_MAKERS[m].m_sPath, sUser, sPass))
					{
						CFoundCamera cam;
						cam.m_sHost = sHost;
						cam.m_nPort = nPort;
						cam.m_sType = _T("HTTP");
						cam.m_nMode = HTTP_MAKERS[m].m_nMode;
						cam.m_sMaker = HTTP_MAKERS[m].m_sName;
						cam.m_sStreamPath = HTTP_MAKERS[m].m_sPath;
						cam.m_sInfo = CString(_T("caminho ")) + HTTP_MAKERS[m].m_sPath + _T(", fabricante: ") + HTTP_MAKERS[m].m_sName + _T(", imagem JPEG recebida");
						sink.OnFound(cam);
						nFound++;
						bHttpFound = TRUE;
					}
				}
				if (bHttpFound)
					mapReported[sHost] = _T("1");
				continue;
			}
			if (nProto == 0)
			{
				// TCP connection succeeded, but the service did not identify itself as RTSP or HTTP.
				CFoundCamera cam;
				cam.m_sHost = sHost;
				cam.m_nPort = nPort;
				cam.m_sType = _T("TCP aberto");
				cam.m_nMode = -1;
				if (nPort == 443)
					cam.m_sInfo = _T("TLS/HTTPS prov\u00e1vel; ContaCam n\u00e3o confirmou v\u00eddeo nessa porta");
				else
					cam.m_sInfo = _T("porta aceita conex\u00e3o, mas servi\u00e7o/v\u00eddeo n\u00e3o identificado");
				sink.OnFound(cam);
				continue;
			}
			if (nProto != 1)
				continue; // not RTSP, next port
			CString sStatus;
			sStatus.Format(_T("C\u00e2mera encontrada em %s:%d..."), sHost, nPort);
			sink.OnStatus(sStatus);
			CFoundCamera cam;
			cam.m_sHost = sHost;
			cam.m_nPort = nPort;
			cam.m_sType = _T("RTSP");
			if ((paMakerModes && paMakerModes->GetSize() > 0) || nMakerMode >= 0)
			{
				int nSelectedMode = nMakerMode;
				CString sSelectedName = sMakerName;
				CString sMakerPath;
				BOOL bMakerFound = FALSE;
				BOOL bHasRtspMode = (paMakerModes == NULL || paMakerModes->GetSize() == 0);
				int nModeCount = (paMakerModes && paMakerModes->GetSize() > 0) ? (int)paMakerModes->GetSize() : 1;
				for (int mi = 0; mi < nModeCount; ++mi)
				{
					if (sink.IsCancelled()) return;
					nSelectedMode = (paMakerModes && paMakerModes->GetSize() > 0) ? (*paMakerModes)[mi] : nMakerMode;
					sSelectedName = (psaMakerNames && mi < psaMakerNames->GetSize()) ? (*psaMakerNames)[mi] : sMakerName;
					if (nSelectedMode < (int)CVideoDeviceDoc::URL_RTSP) continue; // HTTP entries were tested above
					bHasRtspMode = TRUE;
					if (sink.GetSkipMode(nPort) == nSelectedMode) continue;
					BOOL bCredentialAlreadyAdded = FALSE;
					sMakerPath = CVideoDeviceDoc::GetRtspPathAndQuery((CVideoDeviceDoc::NetworkDeviceTypeMode)nSelectedMode, TRUE, sUser, sPass, bCredentialAlreadyAdded);
					if (nHostCount == 1 && !sMakerPath.IsEmpty())
					{
						CString sTest;
						sTest.Format(_T("RTSP porta %d: testando %s"), nPort, sSelectedName);
						sink.OnStatus(sTest);
					}
					if (!sMakerPath.IsEmpty() && RtspDescribe(addr, nAddrLen, sHost, nPort, sMakerPath, sUser, sPass) == 200)
					{
						bMakerFound = TRUE;
						CFoundCamera found = cam;
						found.m_nMode = nSelectedMode; found.m_sMaker = sSelectedName; found.m_sStreamPath = sMakerPath;
						int nDummyPort, nDummyMode;
						CHostPortDlg::MakeUrl(sHost, nPort, sMakerPath, CVideoDeviceDoc::URL_RTSP, found.m_sUrl, nDummyPort, nDummyMode);
						found.m_sInfo.Format(_T("fabricante/caminho: %s, protocolo: RTSP, PORTA: %d, DESCRIBE respondeu"), sSelectedName, nPort);
						TestRtspTransports(sink, addr, nAddrLen, found, sUser, sPass);
						sink.OnFound(found); nFound++;
					}
				}
				if (!bMakerFound && bHasRtspMode)
				{
					if (nHostCount == 1)
					{
						CString sTest;
						sTest.Format(_T("RTSP porta %d: nenhum fabricante respondeu, procurando o caminho automaticamente"), nPort);
						sink.OnStatus(sTest);
					}
					int nFallback = FindRtspPath(addr, nAddrLen, sHost, nPort, sUser, sPass, CString(), sink, sMakerPath);
					if (nFallback <= 0) continue;
					nSelectedMode = ModeFromRtspPath(sMakerPath, &sSelectedName);
					if (sSelectedName.IsEmpty()) sSelectedName = _T("Autom\u00e1tico");
					cam.m_nMode = nSelectedMode; cam.m_sMaker = sSelectedName; cam.m_sStreamPath = sMakerPath;
					int nDummyPort, nDummyMode;
					CHostPortDlg::MakeUrl(sHost, nPort, sMakerPath, CVideoDeviceDoc::URL_RTSP, cam.m_sUrl, nDummyPort, nDummyMode);
					cam.m_sInfo.Format(_T("caminho encontrado automaticamente, protocolo: RTSP, PORTA: %d"), nPort);
					TestRtspTransports(sink, addr, nAddrLen, cam, sUser, sPass);
					sink.OnFound(cam); nFound++;
				}
				continue;
			}
			CString sPath;
			int nRes = FindRtspPath(addr, nAddrLen, sHost, nPort, sUser, sPass, CString(), sink, sPath);
			if (nRes == 0)
				continue; // stream path not found on this port, try the next one
			if (nRes == 1 || nRes == 2)
			{
				int nDummyPort;
				int nDummyMode;
				CHostPortDlg::MakeUrl(sHost, nPort, sPath, CVideoDeviceDoc::URL_RTSP, cam.m_sUrl, nDummyPort, nDummyMode);
				cam.m_nMode = ModeFromRtspPath(sPath, &cam.m_sMaker);
				cam.m_sStreamPath = sPath;
				cam.m_sInfo = _T("caminho ") + sPath;
				if (nRes == 2)
					cam.m_sInfo += _T(" (a c\u00e2mera responde a qualquer caminho, stream principal estimado)");
				if (!cam.m_sMaker.IsEmpty())
					cam.m_sInfo += _T(", fabricante: ") + cam.m_sMaker;
			}
			else
				cam.m_sInfo = sUser.IsEmpty() ? _T("login necess\u00e1rio") : _T("login recusado");
			// Web page and announcements of the same host: maker and model
			for (int w = 0; w < nPortCount; w++)
			{
				int nWeb = aPorts[w];
				if (!(aOpenMask[nHost] & ((DWORD)1 << w)) || !(nWeb == 80 || nWeb == 81 || nWeb == 88 || nWeb == 8000 || nWeb == 8080 || nWeb == 8899))
					continue;
				CString sBrand;
				CString sWeb(WebFingerprint(addr, nAddrLen, sHost, nWeb, sBrand));
				if (!sWeb.IsEmpty())
				{
					cam.m_sInfo += _T(", ") + sWeb;
					if (cam.m_sMaker.IsEmpty() && !sBrand.IsEmpty())
					{
						cam.m_sMaker = sBrand;
						cam.m_sInfo += _T(", fabricante: ") + sBrand;
					}
					break;
				}
			}
			CString sNet;
			if (mapNet.Lookup(sHost, sNet))
				cam.m_sInfo += _T(", ") + sNet;
			cam.m_sInfo.AppendFormat(_T(", protocolo: RTSP/TCP, PORTA: %d"), nPort);
			if (nRes == 1 || nRes == 2)
				TestRtspTransports(sink, addr, nAddrLen, cam, sUser, sPass);
			mapReported[sHost] = _T("1");
			sink.OnFound(cam);
			nFound++;
			break;
		}
	}

	// Announced cameras of the range whose RTSP port was not found
	for (int nH = 0; nH < nHostCount; nH++)
	{
		CString sHost(IpToString(aHosts[nH]));
		CString sNet, sDummy;
		if (!mapNet.Lookup(sHost, sNet) || mapReported.Lookup(sHost, sDummy))
			continue;
		CFoundCamera cam;
		cam.m_sHost = sHost;
		cam.m_nPort = RTSP_DEFAULT_PORT;
		cam.m_sType = _T("UPnP/mDNS");
		cam.m_sInfo = sNet + _T(", porta RTSP n\u00e3o detectada (tente outras portas ou o fabricante)");
		sink.OnFound(cam);
		nFound++;
	}

	CString sDone;
	sDone.Format(_T("Spy conclu\u00eddo: %d c\u00e2mera(s) encontrada(s)."), nFound);
	sink.OnStatus(sDone);
}

void CCameraScanner::ScanDvr(	CScanSink& sink,
								const CString& sHost,
								int nPort,
								const CString& sUser,
								const CString& sPass,
								BOOL bReportSingleCamera)
{
	SOCKADDR_STORAGE addr;
	int nAddrLen;
	if (!ResolveHost(sHost, addr, nAddrLen))
	{
		sink.OnStatus(_T("N\u00e3o foi poss\u00edvel resolver ") + sHost);
		return;
	}

	// Find the channel path format of this DVR/NVR
	sink.OnStatus(_T("Detectando o formato de stream do DVR..."));
	int nTemplate = -1;
	int t;
	for (t = 0; t < DVR_TEMPLATES_COUNT && nTemplate < 0; t++)
	{
		for (int nProbeCh = 1; nProbeCh <= 8 && nTemplate < 0; nProbeCh++)
		{
			if (sink.IsCancelled()) return;
			CString sPath;
			sPath.Format(DVR_TEMPLATES[t].m_sPath, nProbeCh);
			int nCode = RtspDescribe(addr, nAddrLen, sHost, nPort, sPath, sUser, sPass);
			if (nCode == 200) nTemplate = t;
			else if (nCode == 401)
			{
				sink.OnStatus(sUser.IsEmpty() ? _T("O DVR exige usuario e senha.") : _T("Login do DVR recusado: verifique usuario e senha."));
				return;
			}
			else if (nCode == 0 && t == 0 && nProbeCh == 1)
			{
				CString sMsg;
				sMsg.Format(_T("Sem resposta RTSP de %s porta %d."), sHost, nPort);
				sink.OnStatus(sMsg);
				return;
			}
		}
	}
	if (nTemplate < 0)
	{
		sink.OnStatus(_T("Nenhum formato de canal de DVR conhecido: cadastre o DVR como c\u00e2mera e escolha o fabricante."));
		return;
	}

	// A standalone camera answers every channel path: it is not a DVR/NVR and listing 64
	// channels would only repeat the same camera. The cameras on the network are found
	// by the network scan
	CString sBogusPath;
	sBogusPath.Format(DVR_TEMPLATES[nTemplate].m_sPath, 99);
	if (RtspDescribe(addr, nAddrLen, sHost, nPort, sBogusPath, sUser, sPass) == 200)
	{
		CString sMsg;
		sMsg.Format(_T("%s \u00e9 uma c\u00e2mera \u00fanica, n\u00e3o um DVR (responde a todos os canais)."), sHost);
		sink.OnStatus(sMsg);
		if (bReportSingleCamera)
		{
			CFoundCamera cam;
			cam.m_sHost = sHost;
			cam.m_nPort = nPort;
			CString sPath;
			int nRes = FindRtspPath(addr, nAddrLen, sHost, nPort, sUser, sPass, CString(), sink, sPath);
			if (nRes == 1 || nRes == 2)
			{
				int nDummyPort;
				int nDummyMode;
				CHostPortDlg::MakeUrl(sHost, nPort, sPath, CVideoDeviceDoc::URL_RTSP, cam.m_sUrl, nDummyPort, nDummyMode);
				cam.m_nMode = ModeFromRtspPath(sPath, &cam.m_sMaker);
			}
			cam.m_sType = _T("RTSP");
			cam.m_sInfo = _T("c\u00e2mera \u00fanica, caminho ") + sPath;
			sink.OnFound(cam);
		}
		return;
	}

	// Probe every channel: DVRs can have offline gaps or start with a later channel.
	int nFound = 0;
	for (int nCh = 1; nCh <= DVR_MAX_CHANNELS; nCh++)
	{
		if (sink.IsCancelled())
			return;
		CString sStatus;
		sStatus.Format(_T("Verificando canal %d do DVR..."), nCh);
		sink.OnStatus(sStatus);
		CString sPath;
		sPath.Format(DVR_TEMPLATES[nTemplate].m_sPath, nCh);
		if (RtspDescribe(addr, nAddrLen, sHost, nPort, sPath, sUser, sPass) == 200)
		{
			CFoundCamera cam;
			cam.m_sHost = sHost;
			cam.m_nPort = nPort;
			int nDummyPort;
			int nDummyMode;
			CHostPortDlg::MakeUrl(sHost, nPort, sPath, CVideoDeviceDoc::URL_RTSP, cam.m_sUrl, nDummyPort, nDummyMode);
			cam.m_sType.Format(_T("Canal DVR %d"), nCh);
			cam.m_sInfo = DVR_TEMPLATES[nTemplate].m_sName;
			cam.m_nMode = ModeFromRtspPath(sPath, &cam.m_sMaker); // only channel 1 has an entry in the maker list
			if (cam.m_nMode >= 0)
				cam.m_sInfo += _T(", fabricante: ") + cam.m_sMaker;
			sink.OnFound(cam);
			nFound++;
		}
	}
	CString sDone;
	sDone.Format(_T("Varredura do DVR conclu\u00edda: %d canal(is) encontrado(s)."), nFound);
	sink.OnStatus(sDone);
}

/////////////////////////////////////////////////////////////////////////////
// Background scan after the first successful connection

class CCollectSink : public CScanSink
{
public:
	CCollectSink(CScanSink& parent) : m_Parent(parent) { ; };
	virtual void OnFound(const CFoundCamera& cam) { m_Found.Add(cam); };
	virtual void OnStatus(const CString& sStatus) { ; };
	virtual BOOL IsCancelled() { return m_Parent.IsCancelled(); };
	virtual DWORD GetBatchDelayMs() { return m_Parent.GetBatchDelayMs(); };
	CArray<CFoundCamera, const CFoundCamera&> m_Found;
protected:
	CScanSink& m_Parent;
};

static UINT AutoScanThreadProc(LPVOID pParam)
{
	CAutoScanCtx* pCtx = (CAutoScanCtx*)pParam;

	// Other cameras in the network
	CStringArray saExclude;
	saExclude.Add(pCtx->m_sHost);
	CCameraScanner::ScanLan(*pCtx, saExclude, pCtx->m_sUser, pCtx->m_sPass, CString());

	// A DVR/NVR shows its channels on the same address,
	// report them only if there are at least two
	if (pCtx->m_nPort > 0 && !pCtx->IsCancelled())
	{
		CCollectSink DvrSink(*pCtx);
		CCameraScanner::ScanDvr(DvrSink, pCtx->m_sHost, pCtx->m_nPort, pCtx->m_sUser, pCtx->m_sPass, FALSE);
		if (DvrSink.m_Found.GetSize() >= 2)
			pCtx->m_Found.Append(DvrSink.m_Found);
	}

	// Pass the ownership to the main frame
	if (!pCtx->m_hNotify || !::PostMessage(pCtx->m_hNotify, WM_THREADSAFE_AUTOSCAN_DONE, 0, (LPARAM)pCtx))
		delete pCtx;
	return 0;
}

void StartAutoScan(CAutoScanCtx* pCtx)
{
	if (!::AfxBeginThread(AutoScanThreadProc, pCtx, THREAD_PRIORITY_BELOW_NORMAL))
		delete pCtx;
}

/////////////////////////////////////////////////////////////////////////////
// Spy after 2 minutes without connection

// Only addresses of the local network are scanned
static BOOL IsPrivateIpv4(const CString& sHost, DWORD& dwIp)
{
	unsigned long ulAddr = ::inet_addr(CStringA(sHost));
	if (ulAddr == INADDR_NONE || ulAddr == 0)
		return FALSE;
	dwIp = ntohl(ulAddr);
	int a = (int)((dwIp >> 24) & 0xFF);
	int b = (int)((dwIp >> 16) & 0xFF);
	return (a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || (a == 169 && b == 254));
}

/////////////////////////////////////////////////////////////////////////////
// ONVIF: asks the camera itself the address of its streams (GetCapabilities ->
// GetProfiles -> GetStreamUri), with WS-Security UsernameToken authentication

static BOOL Sha1Hash(const BYTE* pData, DWORD dwSize, BYTE* pOut20)
{
	HCRYPTPROV hProv = 0;
	HCRYPTHASH hHash = 0;
	BOOL bOk = FALSE;
	if (::CryptAcquireContext(&hProv, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
	{
		if (::CryptCreateHash(hProv, CALG_SHA1, 0, 0, &hHash))
		{
			DWORD dwLen = 20;
			bOk = ::CryptHashData(hHash, pData, dwSize, 0) && ::CryptGetHashParam(hHash, HP_HASHVAL, pOut20, &dwLen, 0);
			::CryptDestroyHash(hHash);
		}
		::CryptReleaseContext(hProv, 0);
	}
	return bOk;
}

static CStringA XmlEscape(const CStringA& s)
{
	CStringA r(s);
	r.Replace("&", "&amp;");
	r.Replace("<", "&lt;");
	r.Replace(">", "&gt;");
	r.Replace("\"", "&quot;");
	return r;
}

static CStringA XmlUnescape(const CStringA& s)
{
	CStringA r(s);
	r.Replace("&lt;", "<");
	r.Replace("&gt;", ">");
	r.Replace("&quot;", "\"");
	r.Replace("&apos;", "'");
	r.Replace("&amp;", "&");
	r.Trim();
	return r;
}

static CStringA OnvifEnvelope(const CStringA& sBody, const CString& sUser, const CString& sPass)
{
	CStringA sHeader;
	if (!sUser.IsEmpty())
	{
		// PasswordDigest = Base64(SHA1(nonce + created + password))
		BYTE nonce[16];
		for (int i = 0; i < 16; i++)
			nonce[i] = (BYTE)((::GetTickCount() >> (i % 4)) ^ (rand() & 0xFF) ^ (i * 37));
		SYSTEMTIME st;
		::GetSystemTime(&st);
		CStringA sCreated;
		sCreated.Format("%04d-%02d-%02dT%02d:%02d:%02dZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
		CStringA sPassUtf8(CW2A(CStringW(sPass), CP_UTF8));
		CStringA sUserUtf8(CW2A(CStringW(sUser), CP_UTF8));
		CStringA sToHash(CStringA((const char*)nonce, 16) + sCreated + sPassUtf8);
		BYTE digest[20];
		if (Sha1Hash((const BYTE*)(LPCSTR)sToHash, (DWORD)sToHash.GetLength(), digest))
		{
			sHeader.Format(	"<s:Header><Security s:mustUnderstand=\"1\" xmlns=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd\">"
							"<UsernameToken><Username>%s</Username>"
							"<Password Type=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-username-token-profile-1.0#PasswordDigest\">%s</Password>"
							"<Nonce EncodingType=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-soap-message-security-1.0#Base64Binary\">%s</Nonce>"
							"<Created xmlns=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd\">%s</Created>"
							"</UsernameToken></Security></s:Header>",
							(LPCSTR)XmlEscape(sUserUtf8),
							(LPCSTR)Base64Encode(CStringA((const char*)digest, 20)),
							(LPCSTR)Base64Encode(CStringA((const char*)nonce, 16)),
							(LPCSTR)sCreated);
		}
	}
	return "<?xml version=\"1.0\" encoding=\"utf-8\"?><s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\">" +
			sHeader + "<s:Body>" + sBody + "</s:Body></s:Envelope>";
}

// HTTP POST of a SOAP request, returns the HTTP status (0 on network error) and the answer
static int OnvifPost(const SOCKADDR_STORAGE& addr, int nAddrLen, int nPort, const CString& sHost, const CStringA& sPath, const CStringA& sEnvelope, CStringA& sAnswer)
{
	sAnswer.Empty();
	SOCKET s = ConnectTimeout(addr, nAddrLen, nPort, 1500);
	if (s == INVALID_SOCKET)
		return 0;
	CStringA sRequest;
	sRequest.Format("POST %s HTTP/1.0\r\nHost: %s:%d\r\nUser-Agent: ContaCam\r\nContent-Type: application/soap+xml; charset=utf-8\r\nContent-Length: %d\r\nConnection: close\r\n\r\n",
					(LPCSTR)sPath, (LPCSTR)CStringA(sHost), nPort, sEnvelope.GetLength());
	sRequest += sEnvelope;
	int nCode = 0;
	if (::send(s, (LPCSTR)sRequest, sRequest.GetLength(), 0) > 0)
	{
		char buf[2048];
		while (sAnswer.GetLength() < 262144)
		{
			int nRead = ::recv(s, buf, sizeof(buf), 0);
			if (nRead <= 0)
				break;
			sAnswer += CStringA(buf, nRead);
		}
		if (sAnswer.Left(5) == "HTTP/")
		{
			int nSpace = sAnswer.Find(' ');
			if (nSpace > 0)
				nCode = atoi((LPCSTR)sAnswer.Mid(nSpace + 1));
		}
	}
	::closesocket(s);
	return nCode;
}

// Text of the first element named sName (any namespace prefix) found from nStart, empty if none
static CStringA XmlElementText(const CStringA& sXml, const CStringA& sName, int nStart = 0)
{
	CStringA sLower(sXml);
	sLower.MakeLower();
	CStringA sNameLower(sName);
	sNameLower.MakeLower();
	int nPos = nStart;
	while ((nPos = sLower.Find(sNameLower + ">", nPos)) >= 0)
	{
		// must be an opening tag: "<name>" or "<prefix:name>"
		BOOL bOpen = (nPos > 0 && (sLower[nPos - 1] == '<' || (sLower[nPos - 1] == ':' && sLower.ReverseFind('<') >= 0)));
		if (bOpen && sLower[nPos - 1] == ':')
		{
			int nLt = sLower.Left(nPos).ReverseFind('<');
			bOpen = (nLt >= 0 && sLower[nLt + 1] != '/' && sLower.Mid(nLt, nPos - nLt).Find(' ') < 0);
		}
		nPos += sNameLower.GetLength() + 1;
		if (!bOpen)
			continue;
		int nEnd = sXml.Find('<', nPos);
		if (nEnd < 0)
			return CStringA();
		return XmlUnescape(sXml.Mid(nPos, nEnd - nPos));
	}
	return CStringA();
}

// Path and port of an http:// address (nPort is left unchanged if the address has no port)
static CStringA HttpUrlPath(const CStringA& sUrl, int& nPort)
{
	int nScheme = sUrl.Find("://");
	if (nScheme < 0)
		return CStringA();
	int nSlash = sUrl.Find('/', nScheme + 3);
	CStringA sHostPort(nSlash >= 0 ? sUrl.Mid(nScheme + 3, nSlash - nScheme - 3) : sUrl.Mid(nScheme + 3));
	int nColon = sHostPort.ReverseFind(':');
	if (nColon >= 0 && sHostPort.Find(']') < nColon)
		nPort = atoi((LPCSTR)sHostPort.Mid(nColon + 1));
	return (nSlash >= 0) ? sUrl.Mid(nSlash) : CStringA("/");
}

static void OnvifStreams(CScanSink& sink, const CString& sHost, const CString& sUser, const CString& sPass)
{
	SOCKADDR_STORAGE addr;
	int nAddrLen = 0;
	if (!ResolveHost(sHost, addr, nAddrLen))
		return;
	static const int ONVIF_PORTS[] = { 80, 8000, 8080, 8899, 5000, 2020, 888 };
	for (int p = 0; p < (int)(sizeof(ONVIF_PORTS) / sizeof(ONVIF_PORTS[0])); p++)
	{
		if (sink.IsCancelled())
			return;
		int nPort = ONVIF_PORTS[p];
		CString sStatus;
		sStatus.Format(_T("ONVIF porta %d: perguntando os servi\u00e7os da c\u00e2mera..."), nPort);
		sink.OnStatus(sStatus);
		CStringA sAnswer;
		int nCode = OnvifPost(addr, nAddrLen, nPort, sHost, "/onvif/device_service",
							OnvifEnvelope("<GetCapabilities xmlns=\"http://www.onvif.org/ver10/device/wsdl\"><Category>Media</Category></GetCapabilities>", sUser, sPass),
							sAnswer);
		if (nCode == 0)
		{
			sStatus.Format(_T("    ONVIF porta %d: sem resposta"), nPort);
			sink.OnStatus(sStatus);
			continue;
		}
		CStringA sLower(sAnswer);
		sLower.MakeLower();
		if (nCode != 200)
		{
			sStatus.Format(_T("    ONVIF porta %d: recusado (HTTP %d%s)"), nPort, nCode,
							(sLower.Find("notauthorized") >= 0 || nCode == 401) ? _T(", usu\u00e1rio/senha") : _T(""));
			sink.OnStatus(sStatus);
			continue;
		}

		// Media service address (several cameras answer it on another port)
		int nMediaPort = nPort;
		CStringA sMediaPath("/onvif/media_service");
		int nMedia = sLower.Find(":media>");
		if (nMedia < 0)
			nMedia = sLower.Find("<media>");
		if (nMedia >= 0)
		{
			CStringA sXAddr(XmlElementText(sAnswer, "XAddr", nMedia));
			if (!sXAddr.IsEmpty())
			{
				CStringA sXPath(HttpUrlPath(sXAddr, nMediaPort));
				if (!sXPath.IsEmpty())
					sMediaPath = sXPath;
				if (nMediaPort <= 0 || nMediaPort > 65535)
					nMediaPort = nPort;
			}
		}
		sStatus.Format(_T("    ONVIF porta %d: c\u00e2mera ONVIF, servi\u00e7o de m\u00eddia na porta %d %s"), nPort, nMediaPort, (LPCTSTR)CString(sMediaPath));
		sink.OnStatus(sStatus);

		// Profiles
		nCode = OnvifPost(addr, nAddrLen, nMediaPort, sHost, sMediaPath,
						OnvifEnvelope("<GetProfiles xmlns=\"http://www.onvif.org/ver10/media/wsdl\"/>", sUser, sPass), sAnswer);
		CStringArray saTokens;
		if (nCode == 200)
		{
			CStringA sAnsLower(sAnswer);
			sAnsLower.MakeLower();
			int nPos = 0;
			while ((nPos = sAnsLower.Find("token=\"", nPos)) >= 0 && saTokens.GetSize() < 4)
			{
				int nLt = sAnsLower.Left(nPos).ReverseFind('<');
				int nSpace = (nLt >= 0) ? sAnsLower.Find(' ', nLt) : -1;
				CStringA sTag((nLt >= 0 && nSpace > nLt) ? sAnsLower.Mid(nLt + 1, nSpace - nLt - 1) : CStringA());
				nPos += 7;
				int nEnd = sAnswer.Find('"', nPos);
				if (nEnd < 0)
					break;
				if (sTag.Right(8) == "profiles")
				{
					CString sToken(XmlUnescape(sAnswer.Mid(nPos, nEnd - nPos)));
					BOOL bDup = FALSE;
					for (int t = 0; t < saTokens.GetSize() && !bDup; t++)
						bDup = (saTokens[t] == sToken);
					if (!bDup && !sToken.IsEmpty())
						saTokens.Add(sToken);
				}
				nPos = nEnd + 1;
			}
		}
		if (saTokens.GetSize() == 0)
		{
			sStatus.Format(_T("    ONVIF: n\u00e3o foi poss\u00edvel ler os perfis de v\u00eddeo (HTTP %d)"), nCode);
			sink.OnStatus(sStatus);
			continue;
		}

		// Stream address of each profile, verified with DESCRIBE and tested with the four transports
		for (int t = 0; t < saTokens.GetSize(); t++)
		{
			if (sink.IsCancelled())
				return;
			CStringA sBody;
			sBody.Format(	"<GetStreamUri xmlns=\"http://www.onvif.org/ver10/media/wsdl\"><StreamSetup>"
							"<Stream xmlns=\"http://www.onvif.org/ver10/schema\">RTP-Unicast</Stream>"
							"<Transport xmlns=\"http://www.onvif.org/ver10/schema\"><Protocol>RTSP</Protocol></Transport>"
							"</StreamSetup><ProfileToken>%s</ProfileToken></GetStreamUri>", (LPCSTR)XmlEscape(CStringA(saTokens[t])));
			nCode = OnvifPost(addr, nAddrLen, nMediaPort, sHost, sMediaPath, OnvifEnvelope(sBody, sUser, sPass), sAnswer);
			CString sUri(CString(XmlElementText(sAnswer, "Uri")));
			sStatus.Format(_T("ONVIF perfil %s: %s"), (LPCTSTR)saTokens[t], sUri.IsEmpty() ? _T("sem endere\u00e7o de v\u00eddeo") : (LPCTSTR)sUri);
			sink.OnStatus(sStatus);
			BOOL bRtsp = FALSE;
			CString sUrlUser, sUrlPass, sUriHost, sPath;
			int nRtspPort = 0;
			if (sUri.IsEmpty() || !CHostPortDlg::SplitStreamUrl(sUri, bRtsp, sUrlUser, sUrlPass, sUriHost, nRtspPort, sPath) || !bRtsp)
				continue;
			if (nRtspPort <= 0)
				nRtspPort = RTSP_DEFAULT_PORT;
			// The camera may announce an internal address: always use the address that was given
			int nDescribe = RtspDescribe(addr, nAddrLen, sHost, nRtspPort, sPath, sUser, sPass);
			if (nDescribe != 200)
			{
				sStatus.Format(_T("    perfil %s: DESCRIBE respondeu %d"), (LPCTSTR)saTokens[t], nDescribe);
				sink.OnStatus(sStatus);
				continue;
			}
			CFoundCamera cam;
			cam.m_sHost = sHost;
			cam.m_nPort = nRtspPort;
			cam.m_sType = _T("ONVIF");
			cam.m_sStreamPath = sPath;
			CString sMakerName;
			cam.m_nMode = CCameraScanner::ModeFromRtspPath(sPath, &sMakerName);
			cam.m_sMaker = _T("ONVIF perfil ") + saTokens[t] + (sMakerName.IsEmpty() ? CString() : _T(" (") + sMakerName + _T(")"));
			int nDummyPort, nDummyMode;
			CHostPortDlg::MakeUrl(sHost, nRtspPort, sPath, CVideoDeviceDoc::URL_RTSP, cam.m_sUrl, nDummyPort, nDummyMode);
			cam.m_sInfo.Format(_T("endere\u00e7o informado pela pr\u00f3pria c\u00e2mera (ONVIF), perfil %s, PORTA RTSP: %d"), (LPCTSTR)saTokens[t], nRtspPort);
			TestRtspTransports(sink, addr, nAddrLen, cam, sUser, sPass);
			sink.OnFound(cam);
		}
		return; // ONVIF answered on this port: the other ports are the same service
	}
}

static UINT AutoFixThreadProc(LPVOID pParam)
{
	CAutoFixCtx* pCtx = (CAutoFixCtx*)pParam;
	DWORD dwIp = 0;
	if (IsPrivateIpv4(pCtx->m_sHost, dwIp))
	{
		// Try the learned alternative first; if it no longer responds, discover another one.
		if (!pCtx->m_sFallbackUrl.IsEmpty())
		{
			pCtx->OnStatus(_T("Testando a configura\u00e7\u00e3o alternativa salva: ") + pCtx->m_sFallbackUrl);
			BOOL bRtsp = FALSE;
			CString sUrlUser, sUrlPass, sHost, sPath;
			int nPort = 0;
			SOCKADDR_STORAGE addr;
			int nAddrLen = 0;
			if (CHostPortDlg::SplitStreamUrl(pCtx->m_sFallbackUrl, bRtsp, sUrlUser, sUrlPass, sHost, nPort, sPath) &&
				bRtsp && nPort > 0 && ResolveHost(sHost, addr, nAddrLen) &&
				RtspDescribe(addr, nAddrLen, sHost, nPort, sPath, pCtx->m_sUser, pCtx->m_sPass) == 200)
			{
				pCtx->m_Result.m_sHost = sHost;
				pCtx->m_Result.m_nPort = nPort;
				pCtx->m_Result.m_sUrl = pCtx->m_sFallbackUrl;
				pCtx->m_Result.m_sStreamPath = sPath;
				pCtx->m_Result.m_sType = _T("RTSP");
				pCtx->m_Result.m_nMode = CCameraScanner::ModeFromRtspPath(sPath, &pCtx->m_Result.m_sMaker);
				pCtx->m_Result.m_sInfo = _T("Configuracao alternativa salva");
				pCtx->m_bFound = TRUE;
			}
		}
		if (!pCtx->m_bFound && pCtx->m_nFallbackMode >= 0 && pCtx->m_nFallbackMode < (int)CVideoDeviceDoc::URL_RTSP && !pCtx->m_sFallbackPath.IsEmpty())
		{
			int nPort = pCtx->m_nFallbackPort > 0 ? pCtx->m_nFallbackPort : 80;
			SOCKADDR_STORAGE addr; int nAddrLen = 0;
			if (ResolveHost(pCtx->m_sHost, addr, nAddrLen) && HttpProbeImage(addr, nAddrLen, nPort, pCtx->m_sHost, pCtx->m_sFallbackPath, pCtx->m_sUser, pCtx->m_sPass))
			{
				pCtx->m_Result.m_sHost = pCtx->m_sHost; pCtx->m_Result.m_nPort = nPort;
				pCtx->m_Result.m_nMode = pCtx->m_nFallbackMode; pCtx->m_Result.m_sType = _T("HTTP");
				pCtx->m_Result.m_sStreamPath = pCtx->m_sFallbackPath; pCtx->m_Result.m_sInfo = _T("imagem JPEG recebida no endpoint salvo");
				pCtx->m_bFound = TRUE;
			}
		}
		// ONVIF first: the camera itself says the address of its streams
		if (!pCtx->m_bFound || pCtx->m_bCollectAll)
			OnvifStreams(*pCtx, pCtx->m_sHost, pCtx->m_sUser, pCtx->m_sPass);
		if (!pCtx->m_bFound || pCtx->m_bCollectAll)
		{
			static const int DEFAULT_PORTS[] = { 554, 10554, 8554, 5543, 5544, 555, 7070, 88, 8000, 80, 81, 8080, 8899 };
			CArray<int, int> aPorts;
			if (pCtx->m_nOldPort > 0 && pCtx->m_nOldPort <= 65535)
				aPorts.Add(pCtx->m_nOldPort);
			for (int i = 0; i < (int)(sizeof(DEFAULT_PORTS) / sizeof(DEFAULT_PORTS[0])); i++)
				if (DEFAULT_PORTS[i] != pCtx->m_nOldPort) aPorts.Add(DEFAULT_PORTS[i]);
			CArray<CDeviceTypeModePair> aAllModes;
			CHostPortDlg::InitDeviceTypeModeArrayForCB(aAllModes);
			CArray<int, int> aModes;
			CStringArray saNames;
			for (int i = 0; i < aAllModes.GetSize(); ++i)
			{
				if (aAllModes[i].m_dwMode == (DWORD)CVideoDeviceDoc::CROP_CAMERA) continue;
				aModes.Add((int)aAllModes[i].m_dwMode);
				saNames.Add(aAllModes[i].m_sMode);
			}
			CString sPorts;
			for (int i = 0; i < aPorts.GetSize(); i++)
			{
				CString sPort;
				sPort.Format(_T(" %d"), aPorts[i]);
				sPorts += sPort;
			}
			CString sStart;
			sStart.Format(_T("Testando %d portas em %s:%s  (%d fabricantes/protocolos por porta)"), (int)aPorts.GetSize(), pCtx->m_sHost, sPorts, (int)aModes.GetSize());
			pCtx->OnStatus(sStart);
			CCameraScanner::ScanRange(*pCtx, dwIp, dwIp, aPorts, -1, CString(), pCtx->m_sUser, pCtx->m_sPass, &aModes, &saNames);
		}
	}
	else
		pCtx->OnStatus(_T("O endere\u00e7o ") + pCtx->m_sHost + _T(" n\u00e3o \u00e9 da rede local: o Spy s\u00f3 testa c\u00e2meras da rede local."));
	if (!pCtx->m_hNotify || !::PostMessage(pCtx->m_hNotify, WM_THREADSAFE_AUTOFIX_DONE, 0, (LPARAM)pCtx))
		delete pCtx;
	return 0;
}

BOOL StartAutoFix(CAutoFixCtx* pCtx)
{
	if (!::AfxBeginThread(AutoFixThreadProc, pCtx, THREAD_PRIORITY_BELOW_NORMAL))
	{
		delete pCtx;
		return FALSE;
	}
	return TRUE;
}

/////////////////////////////////////////////////////////////////////////////
// Window with the tests of the camera Spy

BEGIN_MESSAGE_MAP(CSpyProgressWnd, CWnd)
	ON_WM_SIZE()
	ON_WM_TIMER()
	ON_WM_CLOSE()
END_MESSAGE_MAP()

#define SPY_PROGRESS_CLOSE_TIMER	1
#define SPY_PROGRESS_MAX_LINES		1000

BOOL CSpyProgressWnd::Create(CWnd* pOwner, CWnd* pPlaceOver, const CString& sTitle)
{
	// Over the top-left corner of the camera picture
	int nWidth = ::SystemDPIScale(600);
	int nHeight = ::SystemDPIScale(260);
	CRect rc(0, 0, nWidth, nHeight);
	if (pPlaceOver && ::IsWindow(pPlaceOver->GetSafeHwnd()))
	{
		CRect rcOver;
		pPlaceOver->GetWindowRect(&rcOver);
		int nMargin = ::SystemDPIScale(8);
		nWidth = min(nWidth, max(rcOver.Width() - 2 * nMargin, ::SystemDPIScale(320)));
		nHeight = min(nHeight, max(rcOver.Height() - 2 * nMargin, ::SystemDPIScale(160)));
		rc = CRect(rcOver.left + nMargin, rcOver.top + nMargin, rcOver.left + nMargin + nWidth, rcOver.top + nMargin + nHeight);
	}
	LPCTSTR lpszClass = ::AfxRegisterWndClass(CS_DBLCLKS, ::LoadCursor(NULL, IDC_ARROW), (HBRUSH)(COLOR_BTNFACE + 1));
	if (!CreateEx(WS_EX_TOOLWINDOW, lpszClass, sTitle, WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME, rc, pOwner, 0))
		return FALSE;
	CRect rcClient;
	GetClientRect(&rcClient);
	if (!m_List.Create(WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | LBS_NOINTEGRALHEIGHT | LBS_NOSEL, rcClient, this, 1))
	{
		DestroyWindow();
		return FALSE;
	}
	m_List.SetFont(CFont::FromHandle((HFONT)::GetStockObject(DEFAULT_GUI_FONT)));
	m_List.SetHorizontalExtent(::SystemDPIScale(1400));
	ShowWindow(SW_SHOWNOACTIVATE);
	return TRUE;
}

void CSpyProgressWnd::AddLine(const CString& sLine)
{
	if (!::IsWindow(m_List.GetSafeHwnd()))
		return;
	CString sTime(CTime::GetCurrentTime().Format(_T("%H:%M:%S  ")));
	if (m_List.GetCount() >= SPY_PROGRESS_MAX_LINES)
		m_List.DeleteString(0);
	int nIndex = m_List.AddString(sTime + sLine);
	if (nIndex >= 0)
		m_List.SetTopIndex(nIndex);
}

void CSpyProgressWnd::Finish(const CString& sResult)
{
	AddLine(sResult);
	AddLine(_T("Sequ\u00eancia de testes conclu\u00edda, esta janela fecha em 4 segundos."));
	if (!m_bFinished)
	{
		m_bFinished = TRUE;
		SetTimer(SPY_PROGRESS_CLOSE_TIMER, 4000, NULL);
	}
}

void CSpyProgressWnd::OnSize(UINT nType, int cx, int cy)
{
	CWnd::OnSize(nType, cx, cy);
	if (::IsWindow(m_List.GetSafeHwnd()))
		m_List.MoveWindow(0, 0, cx, cy);
}

void CSpyProgressWnd::OnTimer(UINT_PTR nIDEvent)
{
	if (nIDEvent == SPY_PROGRESS_CLOSE_TIMER)
	{
		KillTimer(SPY_PROGRESS_CLOSE_TIMER);
		DestroyWindow();
		return;
	}
	CWnd::OnTimer(nIDEvent);
}

void CSpyProgressWnd::OnClose()
{
	// Closing the window only hides the details, the search goes on
	DestroyWindow();
}

/////////////////////////////////////////////////////////////////////////////
// Scan thread of the dialog

class CDlgScanSink : public CScanSink
{
public:
	CDlgScanSink(HWND hWnd, volatile LONG* plCancel) : m_hWnd(hWnd), m_plCancel(plCancel) { ; };
	virtual void OnFound(const CFoundCamera& cam)
	{
		CFoundCamera* p = new CFoundCamera(cam);
		if (!::PostMessage(m_hWnd, WM_SCAN_FOUND, 0, (LPARAM)p))
			delete p;
	};
	virtual void OnStatus(const CString& sStatus)
	{
		CString* p = new CString(sStatus);
		if (!::PostMessage(m_hWnd, WM_SCAN_STATUS, 0, (LPARAM)p))
			delete p;
	};
	virtual BOOL IsCancelled() { return *m_plCancel != 0; };
protected:
	HWND m_hWnd;
	volatile LONG* m_plCancel;
};

struct CScanJob
{
	BOOL m_bSpy;
	DWORD m_dwFirstIp;
	DWORD m_dwLastIp;
	CArray<int, int> m_aPorts;
	int m_nMakerMode;
	CString m_sMakerName;
	CArray<int, int> m_aMakerModes;
	CStringArray m_saMakerNames;
	BOOL m_bLan;
	BOOL m_bDvr;
	CString m_sHost;
	int m_nPort;
	CString m_sUser;
	CString m_sPass;
	CString m_sExclude;
	HWND m_hWnd;
	volatile LONG* m_plCancel;
};

static UINT DlgScanThreadProc(LPVOID pParam)
{
	CScanJob* pJob = (CScanJob*)pParam;
	CDlgScanSink sink(pJob->m_hWnd, pJob->m_plCancel);
	if (pJob->m_bSpy)
	{
		if (pJob->m_aMakerModes.GetSize() == 0)
			CCameraScanner::ScanRange(sink, pJob->m_dwFirstIp, pJob->m_dwLastIp, pJob->m_aPorts, -1, CString(), pJob->m_sUser, pJob->m_sPass);
		else
			CCameraScanner::ScanRange(sink, pJob->m_dwFirstIp, pJob->m_dwLastIp, pJob->m_aPorts, -1, CString(), pJob->m_sUser, pJob->m_sPass, &pJob->m_aMakerModes, &pJob->m_saMakerNames);
		::PostMessage(pJob->m_hWnd, WM_SCAN_DONE, 0, 0);
		delete pJob;
		return 0;
	}
	// A supplied host is checked both for DVR channels and as a standalone IP camera.
	if (pJob->m_bDvr)
		CCameraScanner::ScanDvr(sink, pJob->m_sHost, pJob->m_nPort, pJob->m_sUser, pJob->m_sPass, !pJob->m_bLan);
	if (pJob->m_bDvr && !pJob->m_bLan && !sink.IsCancelled())
	{
		unsigned long ulIp = ::inet_addr(CStringA(pJob->m_sHost));
		if (ulIp != INADDR_NONE && ulIp != 0)
		{
			CArray<int, int> aRtspPorts;
			for (int i = 0; i < LAN_RTSP_PORTS_COUNT; ++i) aRtspPorts.Add(LAN_PORTS[i]);
			DWORD dwIp = ntohl(ulIp);
			CCameraScanner::ScanRange(sink, dwIp, dwIp, aRtspPorts, -1, CString(), pJob->m_sUser, pJob->m_sPass);
		}
	}
	if (pJob->m_bLan && !sink.IsCancelled())
	{
		CStringArray saExclude;
		if (!pJob->m_sExclude.IsEmpty())
			saExclude.Add(pJob->m_sExclude);
		CCameraScanner::ScanLan(sink, saExclude, pJob->m_sUser, pJob->m_sPass, pJob->m_sHost);
	}
	::PostMessage(pJob->m_hWnd, WM_SCAN_DONE, 0, 0);
	delete pJob;
	return 0;
}

/////////////////////////////////////////////////////////////////////////////
// CCameraScanDlg dialog

CCameraScanDlg::CCameraScanDlg(CWnd* pParent /*=NULL*/, UINT nIDTemplate /*=IDD_CAMERASCAN*/)
	: CDialog(nIDTemplate, pParent)
{
	m_bSpy = (nIDTemplate == IDD_SPY);
	m_nSpyTransport = -1;
	m_nDvrPort = RTSP_DEFAULT_PORT;
	m_sSpyFromIp.Empty();
	m_sSpyMask.Empty();
	m_bAutoScanSpy = FALSE;
	m_bAutoScanLan = FALSE;
	m_bAutoScanDvr = FALSE;
	m_nOpened = 0;
	m_pScanThread = NULL;
	m_lCancel = 0;
	m_bScanning = FALSE;
}

CCameraScanDlg::~CCameraScanDlg()
{
	StopScan();
}

BEGIN_MESSAGE_MAP(CCameraScanDlg, CDialog)
	ON_BN_CLICKED(IDC_BUTTON_SCAN_LAN, OnButtonScanLan)
	ON_BN_CLICKED(IDC_BUTTON_SCAN_DVR, OnButtonScanDvr)
	ON_BN_CLICKED(IDC_BUTTON_SCAN_STOP, OnButtonScanStop)
	ON_MESSAGE(WM_SCAN_FOUND, OnScanFound)
	ON_MESSAGE(WM_SCAN_STATUS, OnScanStatus)
	ON_MESSAGE(WM_SCAN_DONE, OnScanDone)
END_MESSAGE_MAP()

BOOL CCameraScanDlg::OnInitDialog()
{
	CDialog::OnInitDialog();

	// List
	CListCtrl* pList = (CListCtrl*)GetDlgItem(IDC_LIST_FOUND_CAMERAS);
	pList->SetExtendedStyle(pList->GetExtendedStyle() | LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT);
	pList->InsertColumn(0, _T("Endere\u00e7o"), LVCFMT_LEFT, 175);
	pList->InsertColumn(1, _T("Tipo"), LVCFMT_LEFT, 75);
	pList->InsertColumn(2, _T("Informa\u00e7\u00f5es"), LVCFMT_LEFT, 200);

	// Login and DVR address
	GetDlgItem(IDC_AUTH_USERNAME)->SetWindowText(m_sUser);
	GetDlgItem(IDC_AUTH_PASSWORD)->SetWindowText(m_sPass);
	CString sDvr(m_sDvrHost);
	if (!sDvr.IsEmpty() && m_nDvrPort != RTSP_DEFAULT_PORT)
		sDvr.Format(_T("%s:%d"), m_sDvrHost, m_nDvrPort);
	if (GetDlgItem(IDC_EDIT_SCAN_DVR))
		GetDlgItem(IDC_EDIT_SCAN_DVR)->SetWindowText(sDvr);

	// Already known results
	for (int i = 0; i < m_Found.GetSize(); i++)
		AddItem(m_Found[i]);
	if (m_Found.GetSize() > 0)
	{
		CString sStatus;
		sStatus.Format(_T("%d c\u00e2mera(s) ou canal(is) encontrado(s), marque as que deseja abrir."), (int)m_Found.GetSize());
		GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(sStatus);
	}

	if (m_bSpy)
		InitSpy();
	EnableDisableCtrls();
	if (m_bSpy && m_bAutoScanSpy)
		StartSpyScan();
	else if (m_bAutoScanLan)
		StartScan(m_sDvrHost.IsEmpty(), !m_sDvrHost.IsEmpty());
	else if (m_bAutoScanDvr)
		StartScan(FALSE, TRUE);

	return TRUE;
}

void CCameraScanDlg::EnableDisableCtrls()
{
	GetDlgItem(IDC_BUTTON_SCAN_LAN)->EnableWindow(!m_bScanning);
	if (GetDlgItem(IDC_BUTTON_SCAN_DVR))
		GetDlgItem(IDC_BUTTON_SCAN_DVR)->EnableWindow(!m_bScanning);
	GetDlgItem(IDC_BUTTON_SCAN_STOP)->EnableWindow(m_bScanning);
}

void CCameraScanDlg::AddItem(const CFoundCamera& cam)
{
	// Avoid duplicates
	for (int i = 0; i < m_Items.GetSize(); i++)
	{
		if (m_Items[i].m_sHost == cam.m_sHost &&
			m_Items[i].m_nPort == cam.m_nPort &&
			m_Items[i].m_nMode == cam.m_nMode &&
			m_Items[i].m_sUrl == cam.m_sUrl &&
				m_Items[i].m_sStreamPath == cam.m_sStreamPath)
			return;
	}

	CListCtrl* pList = (CListCtrl*)GetDlgItem(IDC_LIST_FOUND_CAMERAS);
	CString sAddress;
	if (!cam.m_sUrl.IsEmpty())
		sAddress = cam.m_sUrl;
	else
		sAddress.Format(_T("%s:%d"), cam.m_sHost, cam.m_nPort);
	BOOL bRunning = CHostPortDlg::IsRunningQuiet(	cam.m_sUrl.IsEmpty() ? cam.m_sHost : cam.m_sUrl,
													cam.m_nPort,
													(cam.m_sUrl.IsEmpty() && cam.m_nMode >= 0) ? cam.m_nMode : (int)CVideoDeviceDoc::GENERIC_1_RTSP);
	CString sInfo(cam.m_sInfo);
	if (bRunning)
		sInfo = _T("j\u00e1 aberta, ") + sInfo;
	int nIndex = pList->InsertItem(pList->GetItemCount(), sAddress);
	pList->SetItemText(nIndex, 1, cam.m_sType);
	pList->SetItemText(nIndex, 2, sInfo);
	pList->SetItemData(nIndex, (DWORD_PTR)m_Items.Add(cam));
	pList->SetCheck(nIndex, (!bRunning && (!cam.m_sUrl.IsEmpty() || cam.m_nMode >= 0)) ? TRUE : FALSE);
}

void CCameraScanDlg::StartScan(BOOL bLan, BOOL bDvr)
{
	StopScan();

	GetDlgItem(IDC_AUTH_USERNAME)->GetWindowText(m_sUser);
	GetDlgItem(IDC_AUTH_PASSWORD)->GetWindowText(m_sPass);

	CScanJob* pJob = new CScanJob;
	pJob->m_bSpy = FALSE;
	pJob->m_nMakerMode = -1;
	pJob->m_dwFirstIp = 0;
	pJob->m_dwLastIp = 0;
	pJob->m_bLan = bLan;
	pJob->m_bDvr = bDvr;
	pJob->m_nPort = RTSP_DEFAULT_PORT;
	pJob->m_sUser = m_sUser;
	pJob->m_sPass = m_sPass;
	pJob->m_sExclude = m_sExcludeHost;
	// IP address with optional port: host or host:port
	CString sDvr;
	GetDlgItem(IDC_EDIT_SCAN_DVR)->GetWindowText(sDvr);
	sDvr.Trim();
	if (bDvr && sDvr.IsEmpty())
	{
		GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(_T("Digite primeiro o IP do DVR (host ou host:porta)."));
		delete pJob;
		return;
	}
	int nColon = sDvr.Find(_T(':'));
	if (nColon >= 0)
	{
		int nPort = _ttoi(sDvr.Mid(nColon + 1));
		if (nPort > 0 && nPort <= 65535)
			pJob->m_nPort = nPort;
		sDvr = sDvr.Left(nColon);
	}
	pJob->m_sHost = sDvr;
	pJob->m_hWnd = GetSafeHwnd();
	pJob->m_plCancel = &m_lCancel;
	m_lCancel = 0;

	m_pScanThread = ::AfxBeginThread(DlgScanThreadProc, pJob, THREAD_PRIORITY_BELOW_NORMAL, 0, CREATE_SUSPENDED);
	if (!m_pScanThread)
	{
		delete pJob;
		return;
	}
	m_pScanThread->m_bAutoDelete = FALSE;
	m_pScanThread->ResumeThread();
	m_bScanning = TRUE;
	EnableDisableCtrls();
}

void CCameraScanDlg::StopScan()
{
	if (m_pScanThread)
	{
		// All the network operations have a timeout, the thread ends quickly
		::InterlockedExchange(&m_lCancel, 1);
		::WaitForSingleObject(m_pScanThread->m_hThread, INFINITE);
		delete m_pScanThread;
		m_pScanThread = NULL;
	}
	m_bScanning = FALSE;
}

void CCameraScanDlg::OnButtonScanLan()
{
	if (m_bSpy)
	{
		StartSpyScan();
		return;
	}
	// Empty IP field: sweep the whole local network. If an IP is supplied, scan only that host.
	CString sIp;
	GetDlgItem(IDC_EDIT_SCAN_DVR)->GetWindowText(sIp);
	sIp.Trim();
	StartScan(sIp.IsEmpty(), !sIp.IsEmpty());
}

void CCameraScanDlg::OnButtonScanDvr()
{
	StartScan(FALSE, TRUE);
}

void CCameraScanDlg::OnButtonScanStop()
{
	StopScan();
	GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(_T("Varredura interrompida."));
	EnableDisableCtrls();
}

LRESULT CCameraScanDlg::OnScanFound(WPARAM wparam, LPARAM lparam)
{
	CFoundCamera* p = (CFoundCamera*)lparam;
	if (p)
	{
		AddItem(*p);
		delete p;
	}
	return 0;
}

LRESULT CCameraScanDlg::OnScanStatus(WPARAM wparam, LPARAM lparam)
{
	CString* p = (CString*)lparam;
	if (p)
	{
		GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(*p);
		delete p;
	}
	return 0;
}

LRESULT CCameraScanDlg::OnScanDone(WPARAM wparam, LPARAM lparam)
{
	StopScan(); // the thread has already finished
	EnableDisableCtrls();
	return 0;
}

void CCameraScanDlg::OnOK()
{
	StopScan();
	if (m_bSpy)
	{
		SaveSpySettings();
		CListBox* pTransport = (CListBox*)GetDlgItem(IDC_SPY_TRANSPORT);
		int nTransportMode = pTransport->GetCurSel();
		if (nTransportMode < 0 || nTransportMode > 3) nTransportMode = 1;
		// 0 = TCP only; 1 = TCP then UDP fallback; 2 = UDP only; 3 = camera default.
		m_nSpyTransport = nTransportMode;
	}
	GetDlgItem(IDC_AUTH_USERNAME)->GetWindowText(m_sUser);
	GetDlgItem(IDC_AUTH_PASSWORD)->GetWindowText(m_sPass);

	CWaitCursor WaitCursor;
	CListCtrl* pList = (CListCtrl*)GetDlgItem(IDC_LIST_FOUND_CAMERAS);
	m_nOpened = 0;
	for (int i = 0; i < pList->GetItemCount(); i++)
	{
		if (pList->GetCheck(i))
		{
			int nItem = (int)pList->GetItemData(i);
			if (nItem >= 0 && nItem < m_Items.GetSize())
			{
				CFoundCamera cam(m_Items[nItem]);

				// Yoosee/Gwell cameras only work with the path /onvif1 (Generic /onvif1, RTSP Transport unchecked)
				if (cam.m_sInfo.Find(_T("Yoosee")) != -1 || cam.m_sInfo.Find(_T("Gwell")) != -1)
					cam.m_sUrl.Format(_T("rtsp://%s:%d/onvif1"), cam.m_sHost, cam.m_nPort);
				// Fill the camera maker settings automatically from the stream path
				// (done by OpenNetworkCamera with CCameraScanner::ModeFromRtspPath())

				int nForceMode = (cam.m_sUrl.IsEmpty() && cam.m_nMode >= 0) ? cam.m_nMode : -1;
				if (CHostPortDlg::OpenNetworkCamera(cam.m_sHost, cam.m_nPort, cam.m_sUrl, m_sUser, m_sPass, nForceMode, m_nSpyTransport))
					m_nOpened++;
			}
		}
	}
	if (m_nOpened == 0)
	{
		GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(_T("Marque pelo menos uma c\u00e2mera que ainda n\u00e3o esteja aberta."));
		EnableDisableCtrls();
		return;
	}
	CDialog::OnOK();
}

void CCameraScanDlg::OnCancel()
{
	StopScan();
	CDialog::OnCancel();
}

/////////////////////////////////////////////////////////////////////////////
// Spy dialog

static BOOL ParsePortList(const CString& sText, CArray<int, int>& aPorts)
{
	aPorts.RemoveAll();
	int nPos = 0;
	CString sToken = sText.Tokenize(_T(", ;"), nPos);
	while (!sToken.IsEmpty())
	{
		int nPort = _ttoi(sToken);
		if (nPort > 0 && nPort <= 65535 && aPorts.GetSize() < 32)
			aPorts.Add(nPort);
		sToken = sText.Tokenize(_T(", ;"), nPos);
	}
	return aPorts.GetSize() > 0;
}

void CCameraScanDlg::InitSpy()
{
	CWinApp* pApp = ::AfxGetApp();

	// Empty IP scans the local subnet; mask is optional (dotted decimal or CIDR).
	CString sFrom = pApp->GetProfileString(_T("SpyDlg"), _T("FromIp"), _T(""));
	CString sTo = pApp->GetProfileString(_T("SpyDlg"), _T("ToIp"), _T(""));
	CString sMask = pApp->GetProfileString(_T("SpyDlg"), _T("Mask"), _T(""));
	if (!m_sSpyFromIp.IsEmpty())
	{
		sFrom = m_sSpyFromIp;
		sMask = m_sSpyMask;
	}
	else if (!m_sSpyMask.IsEmpty()) sMask = m_sSpyMask;
	GetDlgItem(IDC_SPY_FROM)->SetWindowText(sFrom);
	GetDlgItem(IDC_SPY_TO)->SetWindowText(m_sSpyFromIp.IsEmpty() ? sTo : _T(""));
	GetDlgItem(IDC_SPY_MASK)->SetWindowText(sMask);
	CString sPorts = pApp->GetProfileString(_T("SpyDlg"), _T("Ports"), _T("554, 10554, 8554, 5543, 5544, 555, 7070, 88, 8000"));
	if (!m_sSpyPorts.IsEmpty()) sPorts = m_sSpyPorts;
	GetDlgItem(IDC_SPY_PORTS)->SetWindowText(sPorts);

	// Camera makers: the first entry is the automatic mode
	CListBox* pMaker = (CListBox*)GetDlgItem(IDC_SPY_MAKER);

	CArray<CDeviceTypeModePair> a;
	CHostPortDlg::InitDeviceTypeModeArrayForCB(a);
	CString sSavedModes = pApp->GetProfileString(_T("SpyDlg"), _T("Makers"), _T(""));
	for (int i = 0; i < a.GetSize(); i++)
	{
		if (a[i].m_dwMode != (DWORD)CVideoDeviceDoc::CROP_CAMERA)
		{
			int nIndex = pMaker->AddString(a[i].m_sMode);
			pMaker->SetItemData(nIndex, (DWORD_PTR)a[i].m_dwMode);
			CString sMode;
			sMode.Format(_T(",%u,"), a[i].m_dwMode);
			CString sSearch(_T(",") + sSavedModes + _T(","));
			if (!m_bAutoScanSpy && !sSavedModes.IsEmpty() && sSearch.Find(sMode) >= 0)
				pMaker->SetSel(nIndex);
		}
	}


	// Four mutually exclusive RTSP transport modes.
	CListBox* pTransport = (CListBox*)GetDlgItem(IDC_SPY_TRANSPORT);
	pTransport->AddString(_T("TCP (somente TCP)"));
	pTransport->AddString(_T("TCP/UDP (TCP primeiro; UDP se falhar)"));
	pTransport->AddString(_T("UDP (somente UDP)"));
	pTransport->AddString(_T("Sem (padr\u00e3o da c\u00e2mera)"));
	int nTransportMode = (int)pApp->GetProfileInt(_T("SpyDlg"), _T("TransportMode"), -1);
	if (nTransportMode < 0 || nTransportMode > 3)
	{
		int nLegacy = (int)pApp->GetProfileInt(_T("SpyDlg"), _T("Transport"), 1);
		if (nLegacy & 8) nTransportMode = 3;
		else if (nLegacy & 4) nTransportMode = 2;
		else if (nLegacy & 2) nTransportMode = 0;
		else nTransportMode = 1;
	}
	pTransport->SetCurSel(nTransportMode);
}

void CCameraScanDlg::SaveSpySettings()
{
	CWinApp* pApp = ::AfxGetApp();
	CString s;
	GetDlgItem(IDC_SPY_FROM)->GetWindowText(s);
	pApp->WriteProfileString(_T("SpyDlg"), _T("FromIp"), s);
	GetDlgItem(IDC_SPY_TO)->GetWindowText(s);
	pApp->WriteProfileString(_T("SpyDlg"), _T("ToIp"), s);
	GetDlgItem(IDC_SPY_MASK)->GetWindowText(s);
	pApp->WriteProfileString(_T("SpyDlg"), _T("Mask"), s);
	GetDlgItem(IDC_SPY_PORTS)->GetWindowText(s);
	pApp->WriteProfileString(_T("SpyDlg"), _T("Ports"), s);
	CListBox* pMaker = (CListBox*)GetDlgItem(IDC_SPY_MAKER);
	CString sModes;
	for (int i = 0; i < pMaker->GetCount(); ++i)
	{
		if (pMaker->GetSel(i) > 0)
		{
			CString sMode;
			sMode.Format(_T("%s%u"), sModes.IsEmpty() ? _T("") : _T(","), (unsigned)pMaker->GetItemData(i));
			sModes += sMode;
		}
	}
	pApp->WriteProfileString(_T("SpyDlg"), _T("Makers"), sModes);
	CListBox* pTransport = (CListBox*)GetDlgItem(IDC_SPY_TRANSPORT);
	int nTransportMode = pTransport->GetCurSel();
	if (nTransportMode < 0 || nTransportMode > 3) nTransportMode = 1;
	pApp->WriteProfileInt(_T("SpyDlg"), _T("TransportMode"), nTransportMode);
}

void CCameraScanDlg::StartSpyScan()
{
	StopScan();
	GetDlgItem(IDC_AUTH_USERNAME)->GetWindowText(m_sUser);
	GetDlgItem(IDC_AUTH_PASSWORD)->GetWindowText(m_sPass);

	// Empty IP scans the first local subnet. An IP alone scans that host; with a mask it scans the subnet.
	CString sFrom, sTo, sMask;
	GetDlgItem(IDC_SPY_FROM)->GetWindowText(sFrom);
	GetDlgItem(IDC_SPY_TO)->GetWindowText(sTo);
	GetDlgItem(IDC_SPY_MASK)->GetWindowText(sMask);
	sFrom.Trim(); sTo.Trim(); sMask.Trim();
	DWORD dwFrom = 0, dwTo = 0;
	if (sFrom.IsEmpty())
	{
		CArray<DWORD, DWORD> aIps, aMasks;
		GetLocalIpv4(aIps, aMasks);
		if (aIps.GetSize() == 0)
		{
			GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(_T("Nenhuma interface IPv4 local encontrada."));
			return;
		}
		DWORD dwMask = aMasks[0];
		dwFrom = (aIps[0] & dwMask) + 1;
		dwTo = (aIps[0] | ~dwMask) - 1;
	}
	else
	{
		unsigned long ulFrom = ::inet_addr(CStringA(sFrom));
		if (ulFrom == INADDR_NONE || ulFrom == 0)
		{
			GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(_T("Endereco IPv4 invalido."));
			return;
		}
		DWORD dwIp = ntohl(ulFrom);
		if (!sMask.IsEmpty())
		{
			DWORD dwMask = 0;
			if (sMask[0] == _T('/'))
			{
				int nPrefix = _ttoi(sMask.Mid(1));
				if (nPrefix < 0 || nPrefix > 32)
				{
					GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(_T("Mascara CIDR invalida; use /0 a /32."));
					return;
				}
				dwMask = (nPrefix == 0) ? 0 : (0xFFFFFFFFUL << (32 - nPrefix));
			}
			else
			{
				unsigned long ulMask = ::inet_addr(CStringA(sMask));
				if (ulMask == INADDR_NONE)
				{
					GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(_T("Mascara invalida; use 255.255.255.0 ou /24."));
					return;
				}
				dwMask = ntohl(ulMask);
			}
			DWORD dwInvMask = ~dwMask;
			if ((dwInvMask & (dwInvMask + 1)) != 0)
			{
				GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(_T("Mascara de rede invalida."));
				return;
			}
			if (dwMask == 0xFFFFFFFFUL) dwFrom = dwTo = dwIp;
			else if (dwMask == 0xFFFFFFFEUL) { dwFrom = dwIp & dwMask; dwTo = dwFrom + 1; }
			else { dwFrom = (dwIp & dwMask) + 1; dwTo = (dwIp | ~dwMask) - 1; }
		}
		else if (sTo.IsEmpty()) dwFrom = dwTo = dwIp;
		else
		{
			unsigned long ulTo = ::inet_addr(CStringA(sTo));
			if (ulTo == INADDR_NONE || ulTo == 0)
			{
				GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(_T("Endereco IPv4 final invalido."));
				return;
			}
			dwFrom = dwIp; dwTo = ntohl(ulTo);
		}
	}
	if (dwFrom > dwTo)
	{
		GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(_T("A mascara ou faixa nao contem enderecos de host."));
		return;
	}
	if (dwTo - dwFrom >= 65536) dwTo = dwFrom + 65535; // maximum 65,536 targets per run
	CScanJob* pJob = new CScanJob;
	pJob->m_bSpy = TRUE;
	pJob->m_bLan = FALSE;
	pJob->m_bDvr = FALSE;
	pJob->m_nPort = RTSP_DEFAULT_PORT;
	pJob->m_dwFirstIp = dwFrom;
	pJob->m_dwLastIp = dwTo;
	CString sPorts;
	GetDlgItem(IDC_SPY_PORTS)->GetWindowText(sPorts);
	if (!ParsePortList(sPorts, pJob->m_aPorts))
	{
		GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(_T("Digite pelo menos uma porta, por exemplo 554, 10554"));
		delete pJob;
		return;
	}
	CListBox* pMaker = (CListBox*)GetDlgItem(IDC_SPY_MAKER);
	pJob->m_nMakerMode = -1;
	for (int mi = 0; mi < pMaker->GetCount(); ++mi)
	{
		if (pMaker->GetSel(mi) > 0)
		{
			pJob->m_aMakerModes.Add((int)pMaker->GetItemData(mi));
			CString sMaker;
			pMaker->GetText(mi, sMaker);
			pJob->m_saMakerNames.Add(sMaker);
		}
	}
			if (pJob->m_aMakerModes.GetSize() == 0)
		{
			CArray<CDeviceTypeModePair> aAllModes;
			CHostPortDlg::InitDeviceTypeModeArrayForCB(aAllModes);
			for (int mi = 0; mi < aAllModes.GetSize(); ++mi)
				if (aAllModes[mi].m_dwMode != (DWORD)CVideoDeviceDoc::CROP_CAMERA)
				{ pJob->m_aMakerModes.Add((int)aAllModes[mi].m_dwMode); pJob->m_saMakerNames.Add(aAllModes[mi].m_sMode); }
		}
pJob->m_sUser = m_sUser;
	pJob->m_sPass = m_sPass;
	pJob->m_hWnd = GetSafeHwnd();
	pJob->m_plCancel = &m_lCancel;
	m_lCancel = 0;
	SaveSpySettings();

	m_pScanThread = ::AfxBeginThread(DlgScanThreadProc, pJob, THREAD_PRIORITY_BELOW_NORMAL, 0, CREATE_SUSPENDED);
	if (!m_pScanThread)
	{
		delete pJob;
		return;
	}
	m_pScanThread->m_bAutoDelete = FALSE;
	CString sCount;
	unsigned long nTargets = (unsigned long)(dwTo - dwFrom + 1);
	if (nTargets > 65536) nTargets = 65536;
	sCount.Format(_T("Varrendo %lu endereco(s) IP..."), nTargets);
	GetDlgItem(IDC_STATIC_SCAN_STATUS)->SetWindowText(sCount);
	m_pScanThread->ResumeThread();
	m_bScanning = TRUE;
	EnableDisableCtrls();
}


#endif
