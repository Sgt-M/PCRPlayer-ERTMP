#pragma once
//[pcr-web] WebView2-based browser dialog.
// Drop-in replacement of the MSHTML/CDHtmlDialog host with the same class name
// and a compatible (modernized) API surface. IHTMLElement* based members were
// replaced by PcrElement (DOM snapshot obtained through the JS bridge).

#include "PcrWeb.h"

#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <mutex>   //[pcr-marsh] bridge payload lists

// context menu kinds (former idocidl CONTEXT_MENU_* values)
enum {
	PCRMENU_DEFAULT    = 0,
	PCRMENU_IMAGE      = 1,
	PCRMENU_CONTROL    = 2,
	PCRMENU_TABLE      = 3,
	PCRMENU_TEXTSELECT = 4,
	PCRMENU_ANCHOR     = 5,
	PCRMENU_UNKNOWN    = 6,
	PCRMENU_VSCROLL    = 9,
	PCRMENU_HSCROLL    = 10
};

// forwarded browser input (see utl::BrowserHook)
#define WM_PCR_BROWSERKEY (WM_APP + 40)   // lParam: const MSG*
#define WM_PCR_DOC        (WM_APP + 41)   // document write finished -> OnDocumentComplete
#define WM_PCR_FATAL      (WM_APP + 42)   //[pcr-hard] webview browser process died -> user notice
#define WM_PCR_ENVSTRM    (WM_APP + 42)   // [pcr-marsh] marshaled env stream -> UI thread
#define WM_PCR_ANCHOR     (WM_APP + 43)   // [pcr-marsh] bridge anchor event -> UI thread; lParam = PcrElement* (queue-owned)
#define WM_PCR_CTX        (WM_APP + 44)   // [pcr-marsh] context menu request -> UI thread; lParam = PcrCtxReq* (queue-owned)

#include <docobj.h>   // OLECMDID_*

//[pcr-web] lightweight element snapshot replacing IHTMLElement*
struct PcrElement {
	std::wstring tag;
	std::wstring id;
	std::wstring cls;    // className
	std::wstring href;   // anchor href (raw attribute) or img src
	std::wstring text;
	std::wstring pres;   //[pcr-next] nearest ancestor [id^="res:"] (display res id)
	double x, y, w, h;   // getBoundingClientRect (CSS px, viewport based)
	double dpr;

	PcrElement() : x(0), y(0), w(0), h(0), dpr(1.0) {}
	bool valid() const { return !tag.empty(); }
	operator bool() const { return valid(); }
};

//[pcr-marsh] context-menu request payload (posted to the UI thread)
struct PcrCtxReq {
	DWORD menuID;
	POINT pt;
	PcrElement el;
};

class CCustomDHtmlDialog : public CDialog
{
	DECLARE_DYNCREATE(CCustomDHtmlDialog)

public:
	CCustomDHtmlDialog();
	CCustomDHtmlDialog(UINT nIDTemplate, CWnd* pParent = NULL);
	virtual ~CCustomDHtmlDialog();

	struct Custom {
		Custom()
			: navigate(false)
			, scroll(false)
			, scrollTop(0)
			, scrollHeight(0)
			, clientHeight(0)
			, dpr(1.0)
		{}
		bool navigate;
		bool scroll;
		long scrollTop;
		long scrollHeight;
		long clientHeight;
		double dpr;
	} custom_;

	typedef std::unordered_map<std::wstring, int> BookmarkMap;

	// state
	bool IsWebReady() const { return ready_; }
	HWND GetSafeBrowserHwnd();                       // WebView2 child window
	void NudgeWebVisible();                          // [pcr-fix] re-sync after SW_SHOWNA
	BOOL GetBrowserSize(CSize& size);

	// synchronous JS evaluation (pumps messages while waiting)
	BOOL Eval(const std::wstring& js, std::wstring* result = NULL, DWORD timeoutMs = 5000);
	std::wstring EvalString(const std::wstring& js, DWORD timeoutMs = 5000);

	// content
	BOOL LoadFromString(const std::wstring& html);   // replaces document (async OnDocumentComplete)
	BOOL AppendDocument(const std::wstring& html);   // appends to body

	// scroll
	BOOL StoreScroll();
	BOOL RestoreScroll(BOOL smooth = TRUE);
	BOOL ScrollToTop();
	BOOL ScrollToBottom();
	BOOL ScrollToBottomBy(long y);
	BOOL EvalWasRefused() const { return evalRefused_ ? TRUE : FALSE; } //[pcr-fix] last Eval failed only due to reentry guard (transient)
	BOOL GetScrollParam(long& scrollTop, long& scrollHeight, long& clientHeight);
	BOOL SmoothScrollTo(long y);   // stepped reveal; y<0 = chase live bottom
	void EvalFire(const std::wstring& js); //[pcr-fix] fire-and-forget script
	//post (scroll writes): immune to the Eval reentry guard and it does not
	//pump messages while waiting.
	void KillSmoothScroll();

	// dom helpers
	BOOL RemoveClassName(const std::wstring& search);
	double GetZoomFactor();                          // physical/logical factor (dpr * zoom)
	BOOL SetZoomFactor(double factor);
	BOOL GetBoundingClientRect(const PcrElement& el, CRect& rc);        // physical px (dpr*zoom)
	BOOL GetBoundingClientZoomRect(const PcrElement& el, CRect& rc);    // same (source compat)
	BOOL GetElementAt(const CPoint& screen, PcrElement& el);            // elementFromPoint
	BOOL GetElementById(const std::wstring& id, PcrElement& el);
	BOOL ScrollIntoViewId(const std::wstring& id);
	BOOL HasResId(const std::wstring& id); //[pcr-next]
	//[pcr-next] roll-over continuation link mapping (CBrowserDlg overrides)
	virtual std::wstring resolveResAnchor(int num, const std::wstring& parentDispId);
	virtual LONG getResBase() const { return 0; }

	//[pcr-web] stepped reveal state (PCR_TIMER_SMOOTH)
	long smoothTarget_;
	bool smoothActive_;
	//[pcr-fix] false while the saved position above is stale (a rejected
	//StoreScroll left it untouched); RestoreScroll must not snap to it.
	bool storeValid_;
	BOOL IsTextArea(const CPoint& screen);

	// selection / clipboard
	BOOL GetSelectedText(std::wstring& text);
	BOOL SelectAll();
	BOOL CopySelectedText();
	BOOL CopyText(const std::wstring& text);
	BOOL CopyAnchorHref(const PcrElement& el);
	BOOL GetAnchorHref(const PcrElement& el, std::wstring& href);
	BOOL OpenWebSearch();
	BOOL IsEnableCommand(ULONG id);
	BOOL GetSource(std::wstring& source);
	void ChangeFocus();

	// search (JS Range based; replaces IHTMLTxtRange bookmarks)
	BOOL CreateBookmarkMap(const std::wstring& search, BookmarkMap& map);
	BOOL CreateBookmarks(const std::wstring& search, std::vector<std::wstring>& bookmarks);
	BOOL SearchNext(const std::wstring& search, bool next, size_t& pos, size_t& total);
	int  HighlightMatches(const std::wstring& search, const std::wstring& styleAttr, int start, int count);
	BOOL UnhighlightMatches();
	BOOL SearchParentIds(const std::wstring& search, const std::wstring& prefix, std::vector<std::wstring>& ids);

// hooks (formerly DHTML event map / IDocHostUIHandler / eventsink)
public:
	virtual void OnDocumentComplete(const std::wstring& url) { url; }
	virtual void OnWebReady() {}
	virtual HRESULT OnBrowserKey(MSG& msg) { msg; return S_FALSE; }
	virtual HRESULT OnBrowserContext(DWORD menuID, POINT* pt, const PcrElement& el) { menuID; pt; el; return S_FALSE; }
	virtual HRESULT OnAnchorMouseClick(const PcrElement& el) { el; return S_OK; }
	virtual HRESULT OnAnchorMouseOver(const PcrElement& el) { el; return S_OK; }
	virtual HRESULT OnAnchorMouseOut(const PcrElement& el) { el; return S_OK; }
	virtual void OnBrowserScroll(bool programmatic) { programmatic; }

protected:
	virtual BOOL OnInitDialog();
	virtual BOOL PreTranslateMessage(MSG* pMsg);
	virtual void OnSize(UINT nType, int cx, int cy);
	virtual void OnTimer(UINT_PTR nIDEvent);
	virtual void OnDestroy();

	afx_msg LRESULT OnBrowserKeyMsg(WPARAM wParam, LPARAM lParam);
	afx_msg LRESULT OnDocMsg(WPARAM wParam, LPARAM lParam);
	afx_msg LRESULT OnPcrFatal(WPARAM wParam, LPARAM lParam); //[pcr-hard]
	//[pcr-marsh] bridge handler marshaling (click/over/out + context menu):
	//the popup dialogs are deleted by the UI thread with no locking, so the
	//web-thread bridge dispatch was a use-after-free. These entries run the
	//virtuals on the dialog's UI thread; payloads are owned by the queue and
	//purged in OnDestroy when the window dies before dispatch.
	afx_msg LRESULT OnPcrAnchor(WPARAM wParam, LPARAM lParam);
	afx_msg LRESULT OnPcrCtx(WPARAM wParam, LPARAM lParam);
	void PostAnchor(int kind, const PcrElement& el);   //0=click 1=over 2=out
	void PostCtx(DWORD menuID, POINT pt, const PcrElement& el);
	std::mutex bridgeMtx_;                 //[pcr-marsh] guards the pending lists
	std::vector<PcrElement*> anchorPending_; //[pcr-marsh]
	std::vector<PcrCtxReq*> ctxPending_;     //[pcr-marsh]
	void SpawnController(ICoreWebView2Environment* env);

	void StartCreate();
	void CreateController();
	void UpdateBounds();
	HWND ResolveWebChild(); // [pcr-fix] lazy child-window lookup
	void DispatchWebMessage(const std::wstring& json);
	void ParseElement(const std::wstring& json, PcrElement& el);
	BOOL EvalBoolOk(const std::wstring& js);

	HRESULT OnControllerCreated(HRESULT result, ICoreWebView2Controller* controller);
	void WireEvents();

	ICoreWebView2Controller* controller_;
	ICoreWebView2* webview_;
	HWND webchild_;
	bool ready_;
	bool inEval_ = false;	//[pcr-hard] reentrancy guard for Eval()
	bool evalRefused_ = false;	//[pcr-fix] last Eval refused by reentry guard
	int recover_ = 0;	//[pcr-hard] renderer auto-recover budget
	virtual void OnWebRecover() {}	//[pcr-hard] derived panes reset their doc state before reload

	bool bridgeOk_;
	bool creating_;
	int navAllow_;
	double scale_;
	std::wstring pendingUrl_;

	EventRegistrationToken tokNavStart_;
	EventRegistrationToken tokNavDone_;
	EventRegistrationToken tokCtx_;
	EventRegistrationToken tokMsg_;
	EventRegistrationToken tokNewWin_;
	EventRegistrationToken tokFail_;

	DECLARE_MESSAGE_MAP()
};
