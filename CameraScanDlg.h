#if !defined(AFX_CAMERASCANDLG_H__5C1E7A62_3B1D_4F0A_9A55_6D2B8E4C1F37__INCLUDED_)
#define AFX_CAMERASCANDLG_H__5C1E7A62_3B1D_4F0A_9A55_6D2B8E4C1F37__INCLUDED_

#pragma once

// CameraScanDlg.h : header file
//
// Searches the local network for IP cameras (ONVIF WS-Discovery + RTSP port scan)
// and enumerates the channels of a DVR/NVR.

#ifdef VIDEODEVICEDOC

// Posted to the main frame, lParam = CAutoScanCtx* (ownership is passed)
#define WM_THREADSAFE_AUTOSCAN_START	WM_USER + 760
#define WM_THREADSAFE_AUTOSCAN_DONE		WM_USER + 761
#define WM_THREADSAFE_AUTOFIX_START		(WM_USER + 762)
#define WM_THREADSAFE_AUTOFIX_DONE		(WM_USER + 763)
// Posted to the main frame by the camera Spy, lParam = new CString("<device path>\t<test detail>")
#define WM_THREADSAFE_AUTOFIX_STATUS	(WM_USER + 764)

/////////////////////////////////////////////////////////////////////////////
// One camera (or one DVR channel) found by the scanner

class CFoundCamera
{
public:
	CFoundCamera() { m_nPort = 0; m_nMode = -1; m_nTransportMask = -1; };
	CString m_sHost;	// IP or hostname
	int m_nPort;		// RTSP port
	CString m_sUrl;		// full RTSP URL when available
	CString m_sStreamPath;	// verified maker path (HTTP or RTSP)
	CString m_sType;	// "RTSP", "ONVIF" or "DVR ch 3"
	CString m_sInfo;	// name / hardware reported by ONVIF or additional notes
	int m_nMode;		// CVideoDeviceDoc::NetworkDeviceTypeMode of the camera maker list, -1 if unknown
	CString m_sMaker;	// name of the entry of the camera maker list
	int m_nTransportMask;	// RTSP transports accepted (bit 0 TCP/UDP, bit 1 TCP, bit 2 UDP, bit 3 Sem), -1 not tested
	// Transport to open the camera with: the first accepted in the order TCP/UDP, TCP, UDP, Sem,
	// as value of the RTSP transport setting (0 TCP, 1 TCP/UDP, 2 UDP, 3 Sem), -1 if unknown
	int GetBestTransport() const
	{
		if (m_nTransportMask <= 0) return -1;
		if (m_nTransportMask & 1) return 1;
		if (m_nTransportMask & 2) return 0;
		if (m_nTransportMask & 4) return 2;
		return 3;
	};
};

/////////////////////////////////////////////////////////////////////////////
// The scanner reports to a sink, the sink methods are called from the scan thread

class CScanSink
{
public:
	virtual ~CScanSink() {};
	virtual void OnFound(const CFoundCamera& cam) = 0;
	virtual void OnStatus(const CString& sStatus) = 0;
	virtual BOOL IsCancelled() = 0;
	// Pause after each batch of connections, used by the background scan so that it
	// does not disturb the streams of the cameras that are already open
	virtual DWORD GetBatchDelayMs() { return 0; };
	// Stream mode (maker list entry) that must not be reported on this port: used to look for a different
	// way to connect than the one already in use
	virtual int GetSkipMode(int nPort) { return -1; };
};

/////////////////////////////////////////////////////////////////////////////
// Scanner

class CCameraScanner
{
public:
	// Sweeps all local IPv4 subnets (max 1022 hosts each) and, if sStartHost is an
	// IPv4 address, also its /24 subnet starting from that address. The hosts in
	// saExcludeHosts are not reported. If sUser/sPass are given they are used
	// to find the RTSP stream path of each camera. All the RTSP ports (554, 10554, ...)
	// that are open on a host are tried
	static void ScanLan(CScanSink& sink,
						const CStringArray& saExcludeHosts,
						const CString& sUser,
						const CString& sPass,
						const CString& sStartHost = _T(""));

	// Enumerates the channels (up to 32) of a DVR/NVR. A standalone camera answers
	// every channel: it is reported once (only if bReportSingleCamera is set)
	static void ScanDvr(CScanSink& sink,
						const CString& sHost,
						int nPort,
						const CString& sUser,
						const CString& sPass,
						BOOL bReportSingleCamera = TRUE);

	// Spy: sweeps the hosts dwFirstIp..dwLastIp (host byte order). On each host, the scanner tries
	// the configured ports and RTSP paths. Maker modes can restrict the search to selected profiles.
	static void ScanRange(CScanSink& sink,
						  DWORD dwFirstIp,
						  DWORD dwLastIp,
						  const CArray<int, int>& aPorts,
						  int nMakerMode,
						  const CString& sMakerName,
						  const CString& sUser,
						  const CString& sPass,
						  const CArray<int, int>* paMakerModes = NULL,
						  const CStringArray* psaMakerNames = NULL);

	// Entry of the camera maker list that uses the given RTSP path, -1 if there is none
	// Same as ScanRange with an explicit list of hosts (host byte order), up to 65536 hosts
	static void ScanHosts(CScanSink& sink,
						  const CArray<DWORD, DWORD>& aHosts,
						  const CArray<int, int>& aPorts,
						  int nMakerMode,
						  const CString& sMakerName,
						  const CString& sUser,
						  const CString& sPass);

	// Parses a free IP specification into a host list. Accepted, separated by comma, semicolon or space:
	// 192.168.1.20 | 192.168.1.1-50 | 192.168.1.1-192.168.3.254 | 192.168.1.* | 192.168.* | 10.0.0.0/22 | 1.18 (last octets
	// on the first local network). Returns FALSE and fills sError if nothing valid was given
	static BOOL ParseIpSpec(const CString& sSpec, CArray<DWORD, DWORD>& aHosts, CString& sError, DWORD dwLocalBase = 0);

	static int ModeFromRtspPath(const CString& sPath, CString* psMakerName = NULL);
};

/////////////////////////////////////////////////////////////////////////////
// Background scan started after the first successful connection of a new
// network camera. Allocate with new and pass it to StartAutoScan(), the
// ownership goes to the thread and then to the main frame which receives it
// with WM_THREADSAFE_AUTOSCAN_DONE (and deletes it)

class CAutoScanCtx : public CScanSink
{
public:
	CAutoScanCtx() { m_nPort = 0; m_hNotify = NULL; m_bCancel = FALSE; };
	virtual void OnFound(const CFoundCamera& cam) { m_Found.Add(cam); };
	virtual void OnStatus(const CString& sStatus) { ; };
	virtual BOOL IsCancelled() { return m_bCancel; };
	virtual DWORD GetBatchDelayMs() { return 150; };

	CString m_sHost;	// host of the camera that has just been connected
	int m_nPort;
	CString m_sUser;
	CString m_sPass;
	HWND m_hNotify;		// window receiving WM_THREADSAFE_AUTOSCAN_DONE
	volatile BOOL m_bCancel;
	CArray<CFoundCamera, const CFoundCamera&> m_Found;
};

void StartAutoScan(CAutoScanCtx* pCtx); // deletes pCtx if the thread cannot be started

/////////////////////////////////////////////////////////////////////////////
// A network camera that does not connect for 2 minutes: the Spy looks for the
// right port and stream path on the same (local network) address. Allocate with
// new and pass it to StartAutoFix(), the ownership goes to the thread and then to
// the main frame which receives it with WM_THREADSAFE_AUTOFIX_DONE (and deletes it)

class CAutoFixCtx : public CScanSink
{
public:
	CAutoFixCtx() { m_nOldPort = 0; m_nOldMode = -1; m_nFallbackPort = 0; m_nFallbackMode = -1; m_hNotify = NULL; m_bCancel = FALSE; m_bFound = FALSE; m_bSilentApply = FALSE; m_bSkipOld = FALSE; m_bLearnOnly = FALSE; m_bAutomatic = FALSE; m_bCollectAll = FALSE; };
	virtual int GetSkipMode(int nPort) { return (m_bSkipOld && nPort == m_nOldPort) ? m_nOldMode : -1; };
	virtual void OnFound(const CFoundCamera& cam)
	{
		if (cam.m_sUrl.IsEmpty() && cam.m_nMode < 0)
			return; // open port without a usable stream
		if (!m_bFound) { m_Result = cam; m_bFound = TRUE; }
		for (int i = 0 ; i < m_aFound.GetSize() ; i++)
		{
			if (m_aFound[i].m_nPort == cam.m_nPort && m_aFound[i].m_nMode == cam.m_nMode && m_aFound[i].m_sUrl == cam.m_sUrl)
				return;
		}
		m_aFound.Add(cam);
		CString sLine;
		sLine.Format(_T(">>> RESPONDEU: %s porta %d - %s %s"), cam.m_sType.IsEmpty() ? _T("RTSP") : (LPCTSTR)cam.m_sType, cam.m_nPort,
					cam.m_sMaker.IsEmpty() ? _T("Autom\u00e1tico") : (LPCTSTR)cam.m_sMaker, (LPCTSTR)cam.m_sStreamPath);
		OnStatus(sLine);
	};
	// Sends the test detail to the window shown over the camera (not for the background learning)
	virtual void OnStatus(const CString& sStatus)
	{
		if (m_bLearnOnly || !m_hNotify || sStatus.IsEmpty())
			return;
		CString* pLine = new CString(m_sDevicePathName + _T("\t") + sStatus);
		if (!::PostMessage(m_hNotify, WM_THREADSAFE_AUTOFIX_STATUS, 0, (LPARAM)pLine))
			delete pLine;
	};
	// Automatic searches stop at the first combination that works; the Spy button (m_bCollectAll)
	// tests all of them to fill the list of detected protocols
	virtual BOOL IsCancelled() { return m_bCancel || (m_bFound && !m_bCollectAll); };
	virtual DWORD GetBatchDelayMs() { return 150; };

	CString m_sDevicePathName;	// the camera that does not connect
	CString m_sHost;
	int m_nOldPort;
	int m_nOldMode;
	CString m_sUser;
	CString m_sPass;
	CString m_sFallbackUrl;
	CString m_sFallbackPath;
	int m_nFallbackPort;
	int m_nFallbackMode;
	HWND m_hNotify;
	volatile BOOL m_bCancel;
	BOOL m_bFound;
	BOOL m_bSkipOld;	// second pass: do not report the stream already in use
	CFoundCamera m_Result;
	BOOL m_bSilentApply;	// manual Spy action: apply immediately without asking
	BOOL m_bLearnOnly;	// registration-time probe: save a working alternative without changing the camera
	BOOL m_bAutomatic;	// timeout recovery: apply silently and preserve linked crop cameras
	BOOL m_bCollectAll;	// test every combination instead of stopping at the first one
	CArray<CFoundCamera, const CFoundCamera&> m_aFound;	// every combination that responded
};

BOOL StartAutoFix(CAutoFixCtx* pCtx); // deletes pCtx and returns FALSE if the thread cannot be started

/////////////////////////////////////////////////////////////////////////////
// Small window shown over a camera while the Spy tests it: one line per test,
// it closes by itself a few seconds after the end of the sequence (self deleting)

class CSpyProgressWnd : public CWnd
{
public:
	CSpyProgressWnd() { m_bFinished = FALSE; };
	BOOL Create(CWnd* pOwner, CWnd* pPlaceOver, const CString& sTitle);
	void AddLine(const CString& sLine);
	void Finish(const CString& sResult);	// last line, then closes after 4 seconds
protected:
	CListBox m_List;
	BOOL m_bFinished;
	virtual void PostNcDestroy() { delete this; };
	afx_msg void OnSize(UINT nType, int cx, int cy);
	afx_msg void OnTimer(UINT_PTR nIDEvent);
	afx_msg void OnClose();
	DECLARE_MESSAGE_MAP()
};

/////////////////////////////////////////////////////////////////////////////
// CCameraScanDlg dialog

class CCameraScanDlg : public CDialog
{
// Construction
public:
	CCameraScanDlg(CWnd* pParent = NULL, UINT nIDTemplate = IDD_CAMERASCAN);
	virtual ~CCameraScanDlg();

// Input
public:
	CString m_sUser;
	CString m_sPass;
	CString m_sDvrHost;
	int m_nDvrPort;
	CString m_sSpyFromIp;	// initial IP from Network/IP Camera
	CString m_sSpyMask;	// optional subnet mask/CIDR
	CString m_sSpyPorts;	// optional initial port list
	BOOL m_bAutoScanSpy;	// start Spy immediately after opening
	BOOL m_bAutoScanLan;	// start scanning the network when the dialog opens
	BOOL m_bAutoScanDvr;	// start enumerating the DVR channels when the dialog opens
	BOOL m_bSpy;			// dialog IDD_SPY: sweep of an IP range with ports, maker and transport selection
	CString m_sExcludeHost;	// this host is not reported by the network scan
	CArray<CFoundCamera, const CFoundCamera&> m_Found;	// already known results

// Output
public:
	int m_nOpened;			// number of cameras opened with OK

	enum { IDD = IDD_CAMERASCAN };

// Implementation
protected:
	void StartScan(BOOL bLan, BOOL bDvr);
	void InitSpy();
	void StartSpyScan();
	void SaveSpySettings();
	int m_nSpyTransport;	// 0 TCP, 1 TCP/UDP fallback, 2 UDP, 3 camera default
	void StopScan();
	void AddItem(const CFoundCamera& cam);
	void EnableDisableCtrls();

	CWinThread* m_pScanThread;
	volatile LONG m_lCancel;
	BOOL m_bScanning;
	CArray<CFoundCamera, const CFoundCamera&> m_Items;

	virtual BOOL OnInitDialog();
	virtual void OnOK();
	virtual void OnCancel();
	afx_msg void OnButtonScanLan();
	afx_msg void OnButtonScanDvr();
	afx_msg void OnButtonScanStop();
	afx_msg LRESULT OnScanFound(WPARAM wparam, LPARAM lparam);
	afx_msg LRESULT OnScanStatus(WPARAM wparam, LPARAM lparam);
	afx_msg LRESULT OnScanDone(WPARAM wparam, LPARAM lparam);
	DECLARE_MESSAGE_MAP()
};

#endif

//{{AFX_INSERT_LOCATION}}
// Microsoft Visual C++ will insert additional declarations immediately before the previous line.

#endif // !defined(AFX_CAMERASCANDLG_H__5C1E7A62_3B1D_4F0A_9A55_6D2B8E4C1F37__INCLUDED_)

