#pragma once

//[pcr-web] WebView2 based BBS browser dialog

#include "CustomDHtmlDialog.h"
#include "PopupBrowserDlg.h"
#include "ExtractDlg.h"
#include "ThreadDlg.h"
#include "BrowserMenu.h"

#include "BBSSkin.h"

#include <unordered_set>
#include <unordered_map>
#include <boost/thread.hpp>
#include <boost/thread/recursive_mutex.hpp>
#include <boost/functional.hpp>

#include <strsafe.h>

// CBrowserDlg dialog

class CBrowserDlg : public CCustomDHtmlDialog
{
	DECLARE_DYNCREATE(CBrowserDlg)

public:
	CBrowserDlg(CWnd* pParent = NULL);   // standard constructor
	virtual ~CBrowserDlg();

// dialog data
#ifdef AFX_DESIGN_TIME
	enum { IDD = IDD_BROWSER, IDH = IDR_HTML_BROWSER };
#endif

	void setUpdateCallback(const boost::function<void()>& callback) { update_ = callback; }
	void refreshSkinFont();	//[pcr-fix] live-apply option font to open docs
	bool getStatus(std::wstring& text);
	size_t getPos() { return this_.pos; }
	void startScroll();
	void stopScroll();
	void hidePopup();

protected:
	CPopupBrowserDlg popup_;
	boost::function<void()> update_;

	struct This {
		This()
			: header(false)
			, complete(false)
			, callback(false)
			, init(true)
			, reset(false)
			, scroll(false)
			, newres(false)
			, first(false)
			, htry(0)
			, pos(0)
			, time(0)
			, resBase(0)
		{}

		bool header;//load new header
		bool complete;//OnDocumentComplete done
		bool callback;//datCallback

		bool init;//new load
		std::wstring url;//thread URL
		bool reset;//reload same URL
		bool scroll;//scrolling
		bool newres;//new posts fetched this callback
		bool first;//load >>1
		int htry;//[pcr-hard] bounded retries for header load refused-on-reentry
		size_t pos;//load position
		DWORD time;
		std::vector<bbs::ResInfo> dat;
		LONG resBase;//[pcr-next] display-number base offset (roll-over continuation)
		std::vector<std::pair<LONG, LONG> > resHist;//[pcr-next] {base, count} of earlier threads in this document
		std::wstring pendingUrl;//[pcr-next] B案 roll-over continuation deferred (separator refused by Eval reentry)
		std::vector<bbs::ResInfo> pendingDat;//[pcr-next] new thread posts held while deferred
		DWORD pendingTick;//[pcr-next] defer start time (bounded retry)
	} this_;

	bool nextThreadSeparator(const std::wstring& url); //[pcr-next]
	void continuationCommit(const std::wstring& url, std::vector<bbs::ResInfo>& dat); //[pcr-next] B案
	std::wstring resolveResAnchor(int num, const std::wstring& parentDispId) override; //[pcr-next]
	LONG getResBase() const override { return this_.resBase; }

	void autoScroll(bool latest = true);
	bool createRes(int size = 0);

protected:
	virtual void DoDataExchange(CDataExchange* pDX);    // DDX/DDV support
	virtual BOOL OnInitDialog();

	DECLARE_MESSAGE_MAP()
public:
	afx_msg void OnSize(UINT nType, int cx, int cy);
	afx_msg void OnCallbackDat();
	afx_msg void OnMouseMove(UINT nFlags, CPoint point);
	afx_msg void OnMouseLeave();
	afx_msg void OnDestroy();
	afx_msg void OnTimer(UINT_PTR nIDEvent);
	afx_msg BOOL OnEraseBkgnd(CDC* pDC);

	//[pcr-web] hooks
	virtual void OnDocumentComplete(const std::wstring& url);
	virtual void OnWebRecover();	//[pcr-hard] reset doc state so recover reload rewrites header
	virtual HRESULT OnBrowserKey(MSG& msg);
	virtual HRESULT OnBrowserContext(DWORD menuID, POINT* pt, const PcrElement& el);
	virtual HRESULT OnAnchorMouseClick(const PcrElement& el);
	virtual HRESULT OnAnchorMouseOver(const PcrElement& el);
	virtual HRESULT OnAnchorMouseOut(const PcrElement& el);
	virtual void OnBrowserScroll(bool programmatic);
};
