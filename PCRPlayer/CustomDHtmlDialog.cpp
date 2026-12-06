// CustomDHtmlDialog.cpp : WebView2 host implementation. ASCII-only.
//[pcr-web] replaces the MSHTML/CDHtmlDialog implementation.

#include "stdafx.h"
#include "PCRPlayer.h"
#include "CustomDHtmlDialog.h"
#include "IMEEdit.h"
#include "Util.h"

#include <wrl/client.h>
#include <wrl/implements.h>
#include <algorithm>   //[pcr-marsh] std::find in payload lists

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

IMPLEMENT_DYNCREATE(CCustomDHtmlDialog, CDialog)

#define PCR_TIMER_ENV (0x50c1)
#define PCR_TIMER_KICK 0xA7C3
//[pcr-web] Win32-timer stepped reveal (Chromium behavior:'smooth' is
//compositor-driven and FREEZES while the browser pane is hidden/covered -
//new-res reveals silently stalled; BBS pane hides when offline). The IE-era
//animated scroll was OS-timer based, so step the scroll ourselves.
#define PCR_TIMER_SMOOTH 0x5A0C
#define PCR_TIMER_RECOVER (0x50D2)  //[pcr-hard] renderer process died -> auto reload

static double ElementScale(const PcrElement& el, double zoom)
{
	double dpr = el.dpr > 0 ? el.dpr : 1.0;
	return dpr * zoom;
}

CCustomDHtmlDialog::CCustomDHtmlDialog()
	: CDialog()
	, controller_(NULL)   //[pcr-web] init COM pointers (see WM_SIZE note)
	, webview_(NULL)
	, webchild_(NULL)
	, ready_(false)
	, bridgeOk_(false)
	, creating_(false)
	, navAllow_(0)
	, scale_(1.0)
	, smoothTarget_(0)
	, smoothActive_(false)
	, storeValid_(false)
{
	::memset(&tokNavStart_, 0, sizeof(tokNavStart_));
	::memset(&tokNavDone_, 0, sizeof(tokNavDone_));
	::memset(&tokMsg_, 0, sizeof(tokMsg_));
	::memset(&tokCtx_, 0, sizeof(tokCtx_));
	::memset(&tokNewWin_, 0, sizeof(tokNewWin_));
	::memset(&tokFail_, 0, sizeof(tokFail_));
}

CCustomDHtmlDialog::CCustomDHtmlDialog(UINT nIDTemplate, CWnd* pParent /*=NULL*/)
	: CDialog(nIDTemplate, pParent)
	, controller_(NULL)   //[pcr-web] must init: WM_SIZE can fire before OnInitDialog
	, webview_(NULL)
	, webchild_(NULL)
	, ready_(false)
	, bridgeOk_(false)
	, creating_(false)
	, navAllow_(0)
	, scale_(1.0)
	, smoothTarget_(0)
	, smoothActive_(false)
	, storeValid_(false)
{
	::memset(&tokNavStart_, 0, sizeof(tokNavStart_));
	::memset(&tokNavDone_, 0, sizeof(tokNavDone_));
	::memset(&tokMsg_, 0, sizeof(tokMsg_));
	::memset(&tokCtx_, 0, sizeof(tokCtx_));
	::memset(&tokNewWin_, 0, sizeof(tokNewWin_));
	::memset(&tokFail_, 0, sizeof(tokFail_));
}

CCustomDHtmlDialog::~CCustomDHtmlDialog()
{
}

// ---------------------------------------------------------------- create

//[pcr-marsh] WebView2 objects belong to the web thread apartment. UI-thread
//code must not call them directly (crash dump: OnSize->UpdateBounds jumped
//into a freed vtable when called cross-apartment). CallWeb runs fn on the
//owning thread, pumping UI messages while waiting; inline on that thread.
static BOOL CallWeb(const std::function<void()>& fn, DWORD timeoutMs = 3000)
{
	if (pcrweb::IsWebThread()) { fn(); return TRUE; }
	struct Ctx { HANDLE ev; volatile BOOL done; } ctx = { NULL, FALSE };
	ctx.ev = CreateEvent(NULL, TRUE, FALSE, NULL);
	if (!ctx.ev) { return FALSE; }
	pcrweb::PostWebTask([&ctx, fn]() { fn(); ctx.done = TRUE; SetEvent(ctx.ev); });
	DWORD t0 = GetTickCount();
	BOOL ok = FALSE;
	for (;;) {
		MSG m;
		while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessage(&m); }
		if (WaitForSingleObject(ctx.ev, 10) == WAIT_OBJECT_0) { ok = TRUE; break; }
		if (GetTickCount() - t0 > timeoutMs) { break; }
	}
	CloseHandle(ctx.ev);
	return ok;
}

//container window used as the WebView2 parent
static BOOL g_ctrRegistered = FALSE;
static HWND MakeWebContainer(HWND dlg, RECT rc)
{
	if (!g_ctrRegistered) {
		WNDCLASSEXW wc = { sizeof(wc) };
		wc.lpfnWndProc = ::DefWindowProcW;
		wc.hInstance = ::GetModuleHandleW(NULL);
		wc.lpszClassName = L"PCRWEB_CTR";
		g_ctrRegistered = ::RegisterClassExW(&wc) != 0;
	}
	if (!g_ctrRegistered) { return NULL; }
	//plain child container inside the dialog (t53: the earlier 'invisible webview'
	//was a missing controller AddRef, NOT the window shape; WS_CHILD verified ok)
	HWND h = ::CreateWindowExW(0, L"PCRWEB_CTR", L"", WS_CHILD | WS_VISIBLE,
		rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
		dlg, NULL, ::GetModuleHandleW(NULL), NULL);
	return h;
}

void CCustomDHtmlDialog::StartCreate()
{
	pcrweb::Log(L"StartCreate tid=%u", ::GetCurrentThreadId());
	if (controller_ || creating_) { return; }
	creating_ = true;
	//[pcr-web] controller creation MUST run inside the environment completion
	//callback (PcrWeb.h note): register a ready-func and let the loader's
	//callback fire CreateController for us.
	HWND hwnd = GetSafeHwnd();
	CCustomDHtmlDialog* self = this;
	pcrweb::RequestEnvironment([hwnd, self](ICoreWebView2Environment* env) {
		//[pcr-t3] MUST spawn the controller inside the env-completion call
		//stack (t3 works / t13,t14,t16 later-context: S_OK but no document
		//pipeline). Runs on the UI thread: env is UI-owned now.
		if (!env) { pcrweb::Log(L"env ready: null"); return; }
		if (!::IsWindow(hwnd)) { pcrweb::Log(L"env ready: hwnd gone"); return; }
		if (self->controller_) { return; }
		self->SpawnController(env);
	});
	// safety timer: clears creating_ on failure / never-arrived callback
	::SetTimer(GetSafeHwnd(), PCR_TIMER_ENV, 500, NULL);
}

void CCustomDHtmlDialog::OnTimer(UINT_PTR nIDEvent)
{
	if (nIDEvent == PCR_TIMER_KICK)
	{
		if (!::IsWindow(GetSafeHwnd())) { return; }
		::KillTimer(GetSafeHwnd(), PCR_TIMER_KICK);
		StartCreate();
		return;
	}

	if (nIDEvent == PCR_TIMER_SMOOTH)
	{
		if (!smoothActive_) { ::KillTimer(GetSafeHwnd(), PCR_TIMER_SMOOTH); return; }
		long top = 0, sh = 0, ch = 0;
		if (!GetScrollParam(top, sh, ch))
		{
			//[pcr-fix] a transient refusal from the Eval reentrancy guard must
			//NOT kill the reveal (that regressed auto-scroll to almost nothing):
			//just keep the timer and retry on the next tick.
			if (evalRefused_) { return; }
			KillSmoothScroll();
			return;
		}
		if (smoothTarget_ < 0) { smoothTarget_ = sh - ch; } // follow live bottom
		static LONG smTick = 0;
		if (++smTick % 8 == 1) { pcrweb::Log(L"smooth tick top=%ld sh=%ld ch=%ld target=%ld", top, sh, ch, smoothTarget_); }
		long rem = smoothTarget_ - top;
		if (rem == 0) { pcrweb::Log(L"smooth reached top=%ld target=%ld", top, smoothTarget_); KillSmoothScroll(); return; }
		long step = rem / 6;
		if (step == 0) { step = (rem > 0) ? 1 : -1; }
		//[pcr-fix] fire-and-forget (no pump, no reentry loss)
		EvalFire(L"pcr.scrollBy(" + std::to_wstring((long long)step) + L")");
		return;
	}

	if (nIDEvent == PCR_TIMER_ENV)
	{
		if (!::IsWindow(GetSafeHwnd())) { return; }
		if (controller_) {
			::KillTimer(GetSafeHwnd(), PCR_TIMER_ENV);
			creating_ = false;
		} else if (pcrweb::GetEnvFailed()) {
			::KillTimer(GetSafeHwnd(), PCR_TIMER_ENV);
			creating_ = false;
			pcrweb::Log(L"env failed -> give up (runtime missing?)");
		}
		return;
	}
	if (nIDEvent == PCR_TIMER_RECOVER)
	{
		//[pcr-hard] renderer died earlier: rebuild the page from scratch.
		::KillTimer(GetSafeHwnd(), PCR_TIMER_RECOVER);
		if (webview_ && ::IsWindow(GetSafeHwnd()))
		{
			OnWebRecover();
			ICoreWebView2* wv = webview_;   //dialog-owned; dies with the pane
			pcrweb::Log(L"web recover reload t=%u", ::GetTickCount());
			CallWeb([wv]() { wv->Reload(); });
		}
		return;
	}

	CDialog::OnTimer(nIDEvent);
}

void CCustomDHtmlDialog::CreateController()
{
	pcrweb::Log(L"CreateController enter");
	ICoreWebView2Environment* env = pcrweb::GetEnvironment();
	if (!env || controller_ || !::IsWindow(GetSafeHwnd())) { return; }

	HWND hwnd = GetSafeHwnd();
	HRESULT hr = env->CreateCoreWebView2Controller(hwnd,
		Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
			[this, hwnd](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
				if (!::IsWindow(hwnd)) { return S_OK; }
				return OnControllerCreated(result, controller);
			}).Get());

	pcrweb::Log(L"CreateController spawn hr=0x%08x", hr);
	if (FAILED(hr)) {
		pcrweb::Log(L"CreateCoreWebView2Controller failed hr=0x%08x", hr);
	}
}

HRESULT CCustomDHtmlDialog::OnControllerCreated(HRESULT result, ICoreWebView2Controller* controller)
{
	pcrweb::Log(L"ctl created hr=0x%08x tid=%u", result, ::GetCurrentThreadId());
	if (FAILED(result) || !controller) {
		pcrweb::Log(L"controller completed hr=0x%08x", result);
		return S_OK;
	}
	controller_ = controller;
	controller_->AddRef();  //[pcr-fix] completion hands us an UNADDREFED pointer;
	                          // without our own ref the glue releases the controller on
	                          // return and the whole webview is torn down (no nav events).
	HRESULT hrCore = controller_->get_CoreWebView2(&webview_);
	pcrweb::Log(L"get_CoreWebView2 hr=0x%08x webview=%p", hrCore, (void*)webview_);
	if (!webview_) { return S_OK; }

	ComPtr<ICoreWebView2Settings> settings;
	webview_->get_Settings(&settings);
	if (settings) {
		settings->put_AreDefaultContextMenusEnabled(FALSE);
		settings->put_AreDevToolsEnabled(FALSE);
		settings->put_IsStatusBarEnabled(FALSE);
		settings->put_IsZoomControlEnabled(FALSE);
	}
	ComPtr<ICoreWebView2Controller4> controller4;
	controller->QueryInterface(IID_PPV_ARGS(&controller4));
	if (controller4) {
		controller4->put_AllowExternalDrop(FALSE); // former put_RegisterAsDropTarget(FALSE)
	}

	UpdateBounds();
	navAllow_ = 3;   //[pcr-web] debug: let initial navigations through
	WireEvents();

	// register bridge, then load a clean about:blank that has window.pcr
	std::wstring bridge = pcrweb::BridgeScript();
	HRESULT hr = webview_->AddScriptToExecuteOnDocumentCreated(bridge.c_str(),
		Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
			[this](HRESULT error, LPCWSTR /*id*/) -> HRESULT {
				if (!::IsWindow(GetSafeHwnd())) { return S_OK; }
				if (FAILED(error)) {
					pcrweb::Log(L"bridge register failed hr=0x%08x", error);
					return S_OK;
				}
				bridgeOk_ = true;
				pcrweb::Log(L"bridge registered");
				navAllow_ = 1;   // the initial blank navigation
				webview_->Navigate(L"about:blank");
				return S_OK;
			}).Get());
	if (FAILED(hr)) { pcrweb::Log(L"AddScript spawn failed hr=0x%08x", hr); }
	else { pcrweb::Log(L"AddScript spawned ok"); }
	return S_OK;
}

void CCustomDHtmlDialog::WireEvents()
{
	pcrweb::Log(L"WireEvents enter");	// navigation: only the initial about:blank is allowed (former OnBeforeNavigate2)
	HRESULT hrW_NavigationStarting = webview_->add_NavigationStarting(
		Callback<ICoreWebView2NavigationStartingEventHandler>(
			[this](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
				BOOL cancel = TRUE;
				if (navAllow_ > 0) { --navAllow_; cancel = FALSE; }
				pcrweb::Log(L"navstart cancel=%d allow=%d", (int)cancel, navAllow_);
				args->put_Cancel(cancel);
				return S_OK;
			}).Get(), &tokNavStart_);

	HRESULT hrW_NavigationCompleted = webview_->add_NavigationCompleted(
		Callback<ICoreWebView2NavigationCompletedEventHandler>(
			[this](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
				if (!::IsWindow(GetSafeHwnd())) { return S_OK; }
				if (!ready_ && bridgeOk_) {
					ready_ = true;
					pcrweb::Log(L"navdone tid=%u t=%u (web ready)", ::GetCurrentThreadId(), ::GetTickCount());
					// locate child window (subclass target for utl::BrowserHook)
					webchild_ = ::FindWindowEx(GetSafeHwnd(), NULL, L"Chrome_WidgetWin_0", NULL);
					pcrweb::Log(L"webchild=%p", (void*)webchild_);
					UpdateBounds();
					OnWebReady();
					// initial document complete (former about:blank eventsink)
					pendingUrl_ = L"about:blank";
					::PostMessageW(GetSafeHwnd(), WM_PCR_DOC, 0, 0);
				}
				return S_OK;
			}).Get(), &tokNavDone_);

	HRESULT hrW_WebMessageReceived = webview_->add_WebMessageReceived(
		Callback<ICoreWebView2WebMessageReceivedEventHandler>(
			[this](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
				if (!::IsWindow(GetSafeHwnd())) { return S_OK; }
				LPWSTR json = NULL;
				if (SUCCEEDED(args->get_WebMessageAsJson(&json)) && json) {
					DispatchWebMessage(json);
					CoTaskMemFree(json);
				}
				return S_OK;
			}).Get(), &tokMsg_);

	// context menu: prefer ICoreWebView2_11 event; JS 'context' message is the fallback
	ComPtr<ICoreWebView2_11> webview11;
	webview_->QueryInterface(IID_PPV_ARGS(&webview11));
	if (webview11) {
		webview11->add_ContextMenuRequested(
			Callback<ICoreWebView2ContextMenuRequestedEventHandler>(
				[this](ICoreWebView2*, ICoreWebView2ContextMenuRequestedEventArgs* args) -> HRESULT {
					if (!::IsWindow(GetSafeHwnd())) { return S_OK; }
					args->put_Handled(TRUE);

					POINT pt = {};
					if (FAILED(args->get_Location(&pt))) {
						::GetCursorPos(&pt);
					} else {
						// get_Location is webview-client (device-independent px); to screen via child
						HWND child = GetSafeBrowserHwnd();
						if (child) { ::ClientToScreen(child, &pt); }
						else { ::ClientToScreen(GetSafeHwnd(), &pt); }
					}

					DWORD menuID = PCRMENU_DEFAULT;
					ComPtr<ICoreWebView2ContextMenuTarget> target;
					if (SUCCEEDED(args->get_ContextMenuTarget(&target)) && target) {
						COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND kind = COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_PAGE;
						target->get_Kind(&kind);
						switch (kind) {
						case COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_IMAGE:
							menuID = PCRMENU_IMAGE;
							break;
						case COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_SELECTED_TEXT:
							menuID = PCRMENU_TEXTSELECT;
							break;
						case COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_AUDIO:
						case COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_VIDEO:
							menuID = PCRMENU_CONTROL;
							break;
						default:
							break;
						}
					}

					PcrElement el;
					GetElementAt(CPoint(pt), el);
					if (menuID == PCRMENU_DEFAULT || menuID == PCRMENU_TEXTSELECT) {
						if (el.valid() && !el.href.empty()) {
							menuID = PCRMENU_ANCHOR;
						} else if (menuID == PCRMENU_DEFAULT) {
							std::wstring sel;
							if (GetSelectedText(sel) && !sel.empty()) { menuID = PCRMENU_TEXTSELECT; }
						}
					}

					PostCtx(menuID, pt, el);	//[pcr-marsh] UI-thread dispatch
					return S_OK;
				}).Get(), &tokCtx_);
	}

	// target=_blank etc.: open with configured external browser
	HRESULT hrW_NewWindowRequested = webview_->add_NewWindowRequested(
		Callback<ICoreWebView2NewWindowRequestedEventHandler>(
			[this](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
				LPWSTR uri = NULL;
				if (SUCCEEDED(args->get_Uri(&uri)) && uri) {
					utl::selectExecute(gl_.value.detail.browser.def, gl_.value.detail.browser.web, uri);
					CoTaskMemFree(uri);
				}
				args->put_Handled(TRUE);
				return S_OK;
			}).Get(), &tokNewWin_);

	HRESULT hrW_ProcessFailed = webview_->add_ProcessFailed(
		Callback<ICoreWebView2ProcessFailedEventHandler>(
			[this](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
				COREWEBVIEW2_PROCESS_FAILED_KIND kind = (COREWEBVIEW2_PROCESS_FAILED_KIND)0;
				args->get_ProcessFailedKind(&kind);
				pcrweb::Log(L"process failed kind=%d", (int)kind);
				//[pcr-hard] forensic detail: exit code when the runtime exposes it
				{
					ICoreWebView2ProcessFailedEventArgs2* p2 = NULL;
					if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&p2))))
					{
						int ec = 0;
						p2->get_ExitCode(&ec);
						pcrweb::Log(L"process failed kind=%d exit=%d t=%u hwnd=%p", (int)kind, ec, ::GetTickCount(), (void*)GetSafeHwnd());
						p2->Release();
					}
				}
				if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED)
				{
					//whole WebView2 runtime gone: nothing in this pane can be
					//revived safely -> say so (posted, so we never block in the
					//callback) and fail fast afterwards.
					ready_ = false;
					::PostMessageW(GetSafeHwnd(), WM_PCR_FATAL, 0, 0);
				}
				else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED ||
					kind == COREWEBVIEW2_PROCESS_FAILED_KIND_FRAME_RENDER_PROCESS_EXITED)
				{
					//content renderer died (GPU/AV/env). Fail fast now, then try a
					//bounded auto-reload: derived panes reset document state in
					//OnWebRecover() so the rebuild rewrites the skin header.
					ready_ = false;
					if (recover_ < 2 && ::IsWindow(GetSafeHwnd()))
					{
						recover_++;
						pcrweb::Log(L"web recover scheduled (%d) t=%u", recover_, ::GetTickCount());
						::SetTimer(GetSafeHwnd(), PCR_TIMER_RECOVER, 1500, NULL);
					}
					else
					{
						pcrweb::Log(L"web recover budget exhausted");
					}
				}
				return S_OK;
			}).Get(), &tokFail_);
	pcrweb::Log(L"WireEvents done");
	pcrweb::Log(L"add_NavigationStarting hr=0x%08x", hrW_NavigationStarting);
	pcrweb::Log(L"add_NavigationCompleted hr=0x%08x", hrW_NavigationCompleted);
	pcrweb::Log(L"add_WebMessageReceived hr=0x%08x", hrW_WebMessageReceived);
	pcrweb::Log(L"add_NewWindowRequested hr=0x%08x", hrW_NewWindowRequested);
	pcrweb::Log(L"add_ProcessFailed hr=0x%08x", hrW_ProcessFailed);
}

// ---------------------------------------------------------------- messages

BEGIN_MESSAGE_MAP(CCustomDHtmlDialog, CDialog)
	ON_MESSAGE(WM_PCR_BROWSERKEY, &CCustomDHtmlDialog::OnBrowserKeyMsg)
	ON_MESSAGE(WM_PCR_DOC, &CCustomDHtmlDialog::OnDocMsg)
	ON_MESSAGE(WM_PCR_FATAL, &CCustomDHtmlDialog::OnPcrFatal)  //[pcr-hard]
	ON_MESSAGE(WM_PCR_ANCHOR, &CCustomDHtmlDialog::OnPcrAnchor) //[pcr-marsh]
	ON_MESSAGE(WM_PCR_CTX, &CCustomDHtmlDialog::OnPcrCtx)       //[pcr-marsh]
	//[pcr-t3] WM_PCR_ENVSTRM hop removed (controller now spawns inside env cb)
END_MESSAGE_MAP()

void CCustomDHtmlDialog::SpawnController(ICoreWebView2Environment* envRaw)
{
	ComPtr<ICoreWebView2Environment> env = envRaw;
	pcrweb::Log(L"SpawnController tid=%u", ::GetCurrentThreadId());
	if (env && !controller_ && ::IsWindow(GetSafeHwnd())) {
		CRect r; GetClientRect(&r);
		HWND container = MakeWebContainer(GetSafeHwnd(), r);
		HWND hwnd = container ? container : GetSafeHwnd();
		pcrweb::Log(L"parent hwnd=%p container=%p", (void*)hwnd, (void*)container);
		HRESULT hrC = env->CreateCoreWebView2Controller(hwnd,
			Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
				[this, hwnd](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
					if (!::IsWindow(hwnd)) { return S_OK; }
					return OnControllerCreated(result, controller);
				}).Get());
		pcrweb::Log(L"CreateController(UI) spawn hr=0x%08x", hrC);
	}
}

LRESULT CCustomDHtmlDialog::OnBrowserKeyMsg(WPARAM, LPARAM lParam)
{
	MSG msg = *(MSG*)lParam;
	return OnBrowserKey(msg);
}

LRESULT CCustomDHtmlDialog::OnDocMsg(WPARAM, LPARAM)
{
	std::wstring url = pendingUrl_;
	pcrweb::Log(L"docmsg");
	OnDocumentComplete(url);
	//[pcr-fix] NOTE: re-wiring after pcr.open()'s document.open() is handled
	// INSIDE the bridge (realm-local watchdog, PcrWeb.cpp) -- host-side re-eval
	// lands in a script world with disjoint globals and cannot wire reliably.
	return 0;
}

//[pcr-hard] WebView2 browser process is gone for this pane: clear notice,
//posted from ProcessFailed so it surfaces outside the COM callback.
afx_msg LRESULT CCustomDHtmlDialog::OnPcrFatal(WPARAM, LPARAM)
{
	static bool s_shown = false;
	if (!s_shown)
	{
		s_shown = true;
		pcrweb::Log(L"web FATAL: browser process gone -> user notice t=%u", ::GetTickCount());
		AfxMessageBox(L"\u5185\u8535BBS\u30d6\u30e9\u30a6\u30b6\u3092\u5229\u7528\u3067\u304d\u306a\u304f\u306a\u308a\u307e\u3057\u305f\u3002\nPCRPlayer\u3092\u7d20\u660e\u306b\u518d\u8d77\u52d5\u3057\u3066\u304f\u3060\u3055\u3044\u3002",
			MB_OK | MB_ICONWARNING);
	}
	return 0;
}

//[pcr-marsh] bridge events used to run handlers on the WebView2 web thread
//while the UI thread deleted popup dialogs without locking ("click an anchor
//inside a popup" crash: garbage-this small memcpy). All bridge-driven
//handlers now hop to the dialog's UI thread through posted messages.
void CCustomDHtmlDialog::PostAnchor(int kind, const PcrElement& el)
{
	PcrElement* p = new PcrElement(el);
	if (!::PostMessageW(GetSafeHwnd(), WM_PCR_ANCHOR, (WPARAM)kind, (LPARAM)p))
	{
		delete p; // window already gone
		return;
	}
	std::lock_guard<std::mutex> lock(bridgeMtx_);
	anchorPending_.push_back(p);
}

void CCustomDHtmlDialog::PostCtx(DWORD menuID, POINT pt, const PcrElement& el)
{
	PcrCtxReq* p = new PcrCtxReq();
	p->menuID = menuID;
	p->pt = pt;
	p->el = el;
	if (!::PostMessageW(GetSafeHwnd(), WM_PCR_CTX, 0, (LPARAM)p))
	{
		delete p;
		return;
	}
	std::lock_guard<std::mutex> lock(bridgeMtx_);
	ctxPending_.push_back(p);
}

LRESULT CCustomDHtmlDialog::OnPcrAnchor(WPARAM wParam, LPARAM lParam)
{
	PcrElement* p = (PcrElement*)lParam;
	{
		std::lock_guard<std::mutex> lock(bridgeMtx_);
		std::vector<PcrElement*>::iterator it = std::find(anchorPending_.begin(), anchorPending_.end(), p);
		if (it != anchorPending_.end()) { anchorPending_.erase(it); }
		else { p = NULL; } //purged by OnDestroy while this message was still queued
	}
	if (p)
	{
		switch ((int)wParam)
		{
		case 0: OnAnchorMouseClick(*p); break;
		case 1: OnAnchorMouseOver(*p); break;
		default: OnAnchorMouseOut(*p); break;
		}
		delete p;
	}
	return 0;
}

LRESULT CCustomDHtmlDialog::OnPcrCtx(WPARAM, LPARAM lParam)
{
	PcrCtxReq* p = (PcrCtxReq*)lParam;
	{
		std::lock_guard<std::mutex> lock(bridgeMtx_);
		std::vector<PcrCtxReq*>::iterator it = std::find(ctxPending_.begin(), ctxPending_.end(), p);
		if (it != ctxPending_.end()) { ctxPending_.erase(it); }
		else { p = NULL; }
	}
	if (p)
	{
		OnBrowserContext(p->menuID, &p->pt, p->el);
		delete p;
	}
	return 0;
}

void CCustomDHtmlDialog::DispatchWebMessage(const std::wstring& json)
{
	std::wstring body = json;
	if (!body.empty() && body[0] == L'"') {
		body = pcrweb::UnwrapJson(body); // older runtimes send the string itself
	}

	std::wstring e;
	if (!pcrweb::JsonGetStr(body, L"e", e)) { return; }

	if (e == L"scroll") {
		double prog = 0;
		pcrweb::JsonGetNum(body, L"prog", prog);
		if (prog == 0) { if (smoothActive_) { pcrweb::Log(L"smooth killed by user-scroll msg"); } KillSmoothScroll(); } // user grabbed the page (IE-era behavior)
		OnBrowserScroll(prog != 0);
		return;
	}

	if (e == L"context") {
		// fallback when ICoreWebView2_11 is unavailable (runtime too old)
		if (tokCtx_.value != 0) { return; } // native handler already active
		double x = 0, y = 0;
		pcrweb::JsonGetNum(body, L"x", x);
		pcrweb::JsonGetNum(body, L"y", y);
		HWND child = GetSafeBrowserHwnd();
		if (!child) { return; }
		double zoom = 1.0;
		if (controller_) {
		ICoreWebView2Controller* zc = controller_;
		CallWeb([zc, &zoom]() { if (zc) { zc->get_ZoomFactor(&zoom); } });
	}
		double dpr = custom_.dpr > 0 ? custom_.dpr : 1.0;
		POINT pt = { (LONG)llround(x * dpr * zoom), (LONG)llround(y * dpr * zoom) };
		::ClientToScreen(child, &pt);
		CPoint sp(pt);
		PcrElement el;
		GetElementAt(sp, el);
		DWORD menuID = PCRMENU_DEFAULT;
		if (el.valid() && !el.href.empty()) { menuID = PCRMENU_ANCHOR; }
		else {
			std::wstring sel;
			if (GetSelectedText(sel) && !sel.empty()) { menuID = PCRMENU_TEXTSELECT; }
		}
		PostCtx(menuID, sp, el);	//[pcr-marsh] UI-thread dispatch
		return;
	}

	PcrElement el;
	ParseElement(body, el);
	//[pcr-fix] 'out' may carry no element (pointer on a blank spot / back
	//into the page from a popup): the host hide decision is cursor-based,
	//IE polled it on every mousemove regardless of hover target.
	if (e == L"out")
	{
		PostAnchor(2, el);	//[pcr-marsh] UI-thread dispatch
		return;
	}
	if (!el.valid()) { return; }

	if (e == L"click")       { PostAnchor(0, el); }	//[pcr-marsh] UI-thread dispatch
	else if (e == L"over")   { PostAnchor(1, el); }	//[pcr-marsh] UI-thread dispatch
}

void CCustomDHtmlDialog::ParseElement(const std::wstring& json, PcrElement& el)
{
	el = PcrElement();
	pcrweb::JsonGetStr(json, L"tag", el.tag);
	pcrweb::JsonGetStr(json, L"id", el.id);
	pcrweb::JsonGetStr(json, L"cls", el.cls);
	pcrweb::JsonGetStr(json, L"href", el.href);
	pcrweb::JsonGetStr(json, L"pres", el.pres); //[pcr-next]
	pcrweb::JsonGetStr(json, L"text", el.text);
	double v = 0;
	if (pcrweb::JsonGetNum(json, L"x", v)) el.x = v;
	if (pcrweb::JsonGetNum(json, L"y", v)) el.y = v;
	if (pcrweb::JsonGetNum(json, L"w", v)) el.w = v;
	if (pcrweb::JsonGetNum(json, L"h", v)) el.h = v;
	if (pcrweb::JsonGetNum(json, L"dpr", v) && v > 0) el.dpr = v;
}

// ---------------------------------------------------------------- lifecycle

//[pcr-web] deferred start (see PCR_TIMER_KICK): WM_INITDIALOG chain kills WebView2 callbacks
BOOL CCustomDHtmlDialog::OnInitDialog()
{
	pcrweb::Log(L"CDHtml ctor-based OnInit enter");
	CDialog::OnInitDialog();
	pcrweb::Log(L"CDHtml base OnInit done -> deferred kick");
	::SetTimer(GetSafeHwnd(), PCR_TIMER_KICK, 15, NULL);
	return TRUE;
}

void CCustomDHtmlDialog::UpdateBounds()
{
	if (!controller_) { return; }
	CRect rc;
	GetClientRect(&rc);
	//[pcr-web-fix] put_Bounds resizes only the WebView2 visual; the PCRWEB_CTR
	// container kept its CREATION size forever and the Chrome child window is
	// clipped to the container's client area — window resizes left everything
	// beyond the original rect blank/misaligned (IE's widget window was moved by
	// the layout itself, so this never showed). Move the container too.
	HWND parent = NULL;
	if (SUCCEEDED(controller_->get_ParentWindow(&parent)) && parent && ::IsWindow(parent)) {
		::MoveWindow(parent, rc.left, rc.top, rc.Width(), rc.Height(), FALSE);
	}
	ICoreWebView2Controller* ctl = controller_;
	CallWeb([ctl, rc]() {
		if (!ctl) { return; }
		HRESULT hrB = ctl->put_Bounds(rc);
		static int s_bt = 0;
		if (s_bt < 6) { s_bt++; pcrweb::Log(L"bounds %ldx%ld hr=0x%08x", (long)rc.Width(), (long)rc.Height(), hrB); }
	});
}

void CCustomDHtmlDialog::NudgeWebVisible()
{
	if (!controller_) { return; }
	//[pcr-fix] hover popups are Created() hidden; the WebView2 runtime keeps the
	//Chrome child windows hidden after such a host is first shown with
	//SW_SHOWNA (visible frame, fully transparent content). Re-sync visibility:
	//API toggle, then force-show the child if the runtime still holds it hidden.
	ICoreWebView2Controller* ctl = controller_;
	CallWeb([ctl]() { if (ctl) { ctl->put_IsVisible(FALSE); ctl->put_IsVisible(TRUE); } });
	HWND child = GetSafeBrowserHwnd();
	if (child && ::IsWindow(child) && ::IsWindowVisible(GetSafeHwnd()) && !::IsWindowVisible(child))
	{
		::ShowWindow(child, SW_SHOWNA);
	}
}

void CCustomDHtmlDialog::OnSize(UINT nType, int cx, int cy)
{
	CDialog::OnSize(nType, cx, cy);
	UpdateBounds();
}

void CCustomDHtmlDialog::OnDestroy()
{
	::KillTimer(GetSafeHwnd(), PCR_TIMER_ENV);
	//[pcr-marsh] drop bridge payloads whose window died before dispatch
	{
		std::lock_guard<std::mutex> lock(bridgeMtx_);
		for (size_t i = 0; i < anchorPending_.size(); ++i) { delete anchorPending_[i]; }
		anchorPending_.clear();
		for (size_t i = 0; i < ctxPending_.size(); ++i) { delete ctxPending_[i]; }
		ctxPending_.clear();
	}
	//[pcr-marsh] teardown on the owning apartment; members cleared now so no
	//UI path touches them again (the posted task keeps its own refs).
	ICoreWebView2* wv = webview_;
	ICoreWebView2Controller* ctl = controller_;
	const EventRegistrationToken tNs = tokNavStart_, tNd = tokNavDone_, tMsg = tokMsg_,
	                          tCtx = tokCtx_, tNw = tokNewWin_, tPf = tokFail_;
	webview_ = NULL;
	controller_ = NULL;
	webchild_ = NULL;
	ready_ = false;
	if (wv || ctl) {
		pcrweb::PostWebTask([wv, ctl, tNs, tNd, tMsg, tCtx, tNw, tPf]() {
			if (wv) {
				ComPtr<ICoreWebView2_11> w11;
				if (SUCCEEDED(wv->QueryInterface(IID_PPV_ARGS(&w11))) && w11) {
					w11->remove_ContextMenuRequested(tCtx);
				}
				wv->remove_NavigationStarting(tNs);
				wv->remove_NavigationCompleted(tNd);
				wv->remove_WebMessageReceived(tMsg);
				wv->remove_NewWindowRequested(tNw);
				wv->remove_ProcessFailed(tPf);
			}
			if (ctl) {
				ctl->put_IsVisible(FALSE);
				ctl->Close();
			}
			if (wv) { wv->Release(); }
			if (ctl) { ctl->Release(); }
		});
	}
	CDialog::OnDestroy();
}

BOOL CCustomDHtmlDialog::PreTranslateMessage(MSG* pMsg)
{
	if (pMsg->message == WM_KEYDOWN)
	{
		if (pMsg->wParam == VK_RETURN || pMsg->wParam == VK_ESCAPE)
		{
			return FALSE;
		}
	}
	return CDialog::PreTranslateMessage(pMsg);
}

// ---------------------------------------------------------------- state / js

HWND CCustomDHtmlDialog::ResolveWebChild()
{
	if (!::IsWindow(GetSafeHwnd())) { return NULL; }
	//[pcr-fix] WebView2's child window (Chrome_WidgetWin_0) may not exist yet at
	//the first NavigationCompleted (popups are created hidden/1x1 and sized
	//later), which left webchild_ NULL forever: ClientToScreen no-ops (popup
	//positioned at screen 0,0) and GetBrowserSize fails (calcWindowSize aborts
	//-> SetWindowPos never runs -> blank unpositioned popup). Re-lookup lazily.
	HWND ctr = ::FindWindowEx(GetSafeHwnd(), NULL, L"PCRWEB_CTR", NULL);
	HWND scope = ctr ? ctr : GetSafeHwnd();
	HWND child = ::FindWindowEx(scope, NULL, L"Chrome_WidgetWin_0", NULL);
	if (!child) { child = ::FindWindowEx(scope, NULL, L"Chrome_WidgetWin_1", NULL); }
	if (!child) { child = ::FindWindowEx(GetSafeHwnd(), NULL, L"Chrome_WidgetWin_0", NULL); }
	if (child) { webchild_ = child; }
	return webchild_;
}

HWND CCustomDHtmlDialog::GetSafeBrowserHwnd()
{
	if ((!webchild_ || !::IsWindow(webchild_)) && ready_) { ResolveWebChild(); }
	return webchild_;
}

BOOL CCustomDHtmlDialog::GetBrowserSize(CSize& size)
{
	HWND hwnd = GetSafeBrowserHwnd();
	if (!hwnd || !::IsWindow(hwnd)) { return FALSE; }
	CRect rc;
	::GetClientRect(hwnd, &rc);
	size = rc.Size();
	return TRUE;
}

BOOL CCustomDHtmlDialog::Eval(const std::wstring& js, std::wstring* result, DWORD timeoutMs)
{
	if (!webview_ || !ready_) { return FALSE; }
	//[pcr-hard] Eval() pumps the message loop while waiting, so handlers run
	//inside that pump used to re-enter Eval() (doccomplete/WM_PCR_DOC/timers
	//during startup): nested pumps share the COM wait and are the suspect in
	//the "freeze ~5s then die on some machines" reports (5s == Eval default
	//timeout). Nested calls are refused now; callers retry via their own
	//posted messages once the outer wait unwinds.
	if (inEval_)
	{
		evalRefused_ = true;
		pcrweb::Log(L"eval reentry skip: %.60s", js.c_str());
		return FALSE;
	}
	evalRefused_ = false;
	struct EvalGuard { bool& f; ~EvalGuard() { f = false; } } guard = { inEval_ };
	inEval_ = true;

	struct Ctx {
		HANDLE ev;
		HRESULT hr;
		std::wstring val;
		volatile bool done;
	} ctx = { NULL, E_FAIL, std::wstring(), false };
	ctx.ev = CreateEvent(NULL, TRUE, FALSE, NULL);
	if (!ctx.ev) { return FALSE; }

	ICoreWebView2* wvEval = webview_;
	std::wstring jsCopy = js;
	HRESULT hr = E_FAIL;
	std::function<void()> spawn = [wvEval, jsCopy, &ctx, &hr]() {
		if (!wvEval) { hr = E_POINTER; return; }
		hr = wvEval->ExecuteScript(jsCopy.c_str(),
			Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
				[&ctx](HRESULT error, LPCWSTR result) -> HRESULT {
					ctx.hr = error;
					if (result) { ctx.val = result; }
					ctx.done = true;
					SetEvent(ctx.ev);
					return S_OK;
				}).Get());
	};
	if (!CallWeb(spawn, timeoutMs)) { CloseHandle(ctx.ev); return FALSE; }
	if (FAILED(hr)) { CloseHandle(ctx.ev); return FALSE; }

	DWORD t0 = GetTickCount();
	//[pcr-fix] this pump used raw Translate+Dispatch, silently bypassing
	//CWnd::PreTranslateMessage the main loop runs - window keybindings
	//were lost while any Eval waited (auto-scroll Eval holds the pump most
	//of the time: the persistent Shift+Enter-newline in the BBS write box
	//survived every PreTranslate-side fix). Route through the same
	//AfxCallPreTranslate walk the framework does (extern decl: MFC does not
	//export it in a header). Nested pumps may pull the same hotkey twice,
	//so a VK_RETURN/WM_CHAR already consumed inside THIS pump frame is
	//dropped (double-post guard); the main-loop path keeps repeat semantics.
	//AfxCallPreTranslate is internal to MFC (not linkable); replicate its
	//walk: every ancestor CWnd gets its PreTranslateMessage, bottom-up.
	int vkReturnSeen = 0; //[pcr-fix] count of Enter consumed in this pump
	while (!ctx.done) {
		MSG m;
		while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) {
			if (m.message == WM_KEYDOWN && m.wParam == VK_RETURN && vkReturnSeen > 0)
			{
				continue; //[pcr-fix] nested pump re-saw the held Enter: drop
			}
			if ((m.message == WM_KEYDOWN && m.wParam == VK_RETURN) ||
				(m.message == WM_CHAR && (m.wParam == 0x0D || m.wParam == 0x0A)))
			{
				++vkReturnSeen;
			}
			CWnd* pw = (m.hwnd ? CWnd::FromHandlePermanent(m.hwnd) : NULL);
			if (pw) {
				BOOL consumed = FALSE;
				for (CWnd* pa = pw; pa != NULL; pa = pa->GetParent())
				{
					if (pa->PreTranslateMessage(&m)) { consumed = TRUE; break; }
				}
				if (consumed) { continue; }
			}
			TranslateMessage(&m);
			DispatchMessage(&m);
		}
		if (WaitForSingleObject(ctx.ev, 10) == WAIT_OBJECT_0) { break; }
		if (GetTickCount() - t0 > timeoutMs) { break; }
	}
	CloseHandle(ctx.ev);

	if (!ctx.done || FAILED(ctx.hr)) { return FALSE; }
	if (result) {
		// ExecuteScript JSON-encodes the value; strip one string wrapper so
		// bridge JSON objects ("{...}") parse directly.
		*result = pcrweb::UnwrapJson(ctx.val);
	}
	return TRUE;
}

BOOL CCustomDHtmlDialog::EvalBoolOk(const std::wstring& js)
{
	pcrweb::Log(L"evalboolok: %.40s", js.c_str());
	std::wstring r;
	if (!Eval(js, &r)) { return FALSE; }
	return r.find(L"ok") != std::wstring::npos;
}

//[pcr-fix] fire-and-forget script post: scroll writes (scrollBy/scrollTo)
//do not need a result, but Eval() waits by pumping messages and its
//reentry guard silently DROPS refused calls - the reveal crawl ran right
//through that contention (lost scrollBy steps, plus the pump storm).
//Posting the task removes scroll writes from Eval entirely. webview_ is
//AddRef'd until the completion handler runs, so a dialog destroyed in
//between stays safe.
void CCustomDHtmlDialog::EvalFire(const std::wstring& js)
{
	if (!webview_ || !ready_) { return; }
	ICoreWebView2* wv = webview_;
	wv->AddRef();
	std::wstring copy = js;
	pcrweb::PostWebTask([wv, copy]() {
		HRESULT hr = wv->ExecuteScript(copy.c_str(),
			Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
				[wv](HRESULT, LPCWSTR) -> HRESULT { wv->Release(); return S_OK; }).Get());
		if (FAILED(hr)) { wv->Release(); }
	});
}

std::wstring CCustomDHtmlDialog::EvalString(const std::wstring& js, DWORD timeoutMs)
{
	std::wstring r;
	if (!Eval(js, &r, timeoutMs)) { return std::wstring(); }
	return pcrweb::UnwrapJson(r);
}

// ---------------------------------------------------------------- content

BOOL CCustomDHtmlDialog::LoadFromString(const std::wstring& html)
{
	KillSmoothScroll(); // document swap kills any running reveal
	std::wstring js = L"pcr.open(\"" + pcrweb::JsEscape(html) + L"\")";
	pcrweb::Log(L"open eval %d chars", (int)html.size());
	if (!EvalBoolOk(js)) { return FALSE; }
	//[pcr-fix] the bridge re-evaluation runs on WM_PCR_DOC (OnDocMsg), NOT here:
	// right after document.close() the parser is still finalizing and evaluating
	// now binds to an intermediate document that gets discarded (hover/click
	// listeners silently lost -- the WebView2-port regression).
	pcrweb::Log(L"open eval done");
	pendingUrl_ = L"about:blank";
	::PostMessageW(GetSafeHwnd(), WM_PCR_DOC, 0, 0);
	return TRUE;
}

BOOL CCustomDHtmlDialog::AppendDocument(const std::wstring& html)
{
	std::wstring js = L"pcr.append(\"" + pcrweb::JsEscape(html) + L"\")";
	return EvalBoolOk(js);
}

// ---------------------------------------------------------------- scroll

BOOL CCustomDHtmlDialog::GetScrollParam(long& scrollTop, long& scrollHeight, long& clientHeight)
{
	std::wstring r;
	if (!Eval(L"pcr.scroll()", &r)) { return FALSE; }
	double top = 0, sh = 0, ch = 0, dpr = 0;
	if (!pcrweb::JsonGetNum(r, L"top", top)) { return FALSE; }
	if (!pcrweb::JsonGetNum(r, L"sh", sh)) { return FALSE; }
	if (!pcrweb::JsonGetNum(r, L"ch", ch)) { return FALSE; }
	if (pcrweb::JsonGetNum(r, L"dpr", dpr) && dpr > 0) { custom_.dpr = dpr; }
	scrollTop = (long)top;
	scrollHeight = (long)sh;
	clientHeight = (long)ch;
	return TRUE;
}

BOOL CCustomDHtmlDialog::StoreScroll()
{
	//[pcr-fix] remember success: a rejected read (Eval reentry) leaves the
	//members holding the PREVIOUS poll's position, which RestoreScroll
	//used to snap to - the reported 'jumps back to where the last write
	//check was' on busy threads.
	storeValid_ = GetScrollParam(custom_.scrollTop, custom_.scrollHeight, custom_.clientHeight);
	return storeValid_;
}

BOOL CCustomDHtmlDialog::RestoreScroll(BOOL smooth)
{
	long top = 0, sh = 0, ch = 0;
	if (!GetScrollParam(top, sh, ch)) { return FALSE; }
	custom_.scroll = true;
	//[pcr-fix] while a reveal is running it OWNS the scroll: retarget it at
	//the (grown) live bottom instead of killing it and snapping to a saved
	//position. A batch arriving mid-catch-up must not rewind the view.
	if (smoothActive_)
	{
		smoothTarget_ = sh - ch;
		return TRUE;
	}
	if (!storeValid_)
	{
		//[pcr-fix] stale store: hold the live position rather than snapping
		//back to the previous poll's spot.
		return TRUE;
	}
	//[pcr-web] "was at bottom" -> stepped reveal to the (possibly grown) bottom
	//like IE's animated window.scroll; otherwise snap back to the saved
	//position (a document swap must not animate). Resize restores pass
	//smooth=FALSE.
	if (custom_.scrollHeight - custom_.clientHeight - custom_.scrollTop <= 0)
	{
		if (smooth) { return SmoothScrollTo(-1); } // -1 = live bottom
		EvalFire(L"pcr.scrollTo(" + std::to_wstring((long long)sh) + L", 0)");
		return TRUE;
	}
	KillSmoothScroll();
	EvalFire(L"pcr.scrollTo(" + std::to_wstring((long long)custom_.scrollTop) + L", 0)");
	return TRUE;
}

BOOL CCustomDHtmlDialog::ScrollToTop()
{
	custom_.scroll = true;
	if (SmoothScrollTo(0)) { return TRUE; }
	EvalFire(L"pcr.scrollTo(0, 0)");
	return TRUE;
}

BOOL CCustomDHtmlDialog::ScrollToBottom()
{
	long top = 0, sh = 0, ch = 0;
	if (!GetScrollParam(top, sh, ch)) { return FALSE; }
	custom_.scroll = true;
	if (SmoothScrollTo(-1)) { return TRUE; }
	EvalFire(L"pcr.scrollTo(" + std::to_wstring((long long)sh) + L", 0)");
	return TRUE;
}

//[pcr-web] stepped reveal: 10ms Win32 timer, ease-out step (rem/6, min 1px),
//works with zero compositor frames. y<0 = keep chasing the live bottom.
BOOL CCustomDHtmlDialog::SmoothScrollTo(long y)
{
	if (!IsWebReady()) { return FALSE; }
	long top = 0, sh = 0, ch = 0;
	if (!GetScrollParam(top, sh, ch)) { return FALSE; }
	if (y >= 0 && y > sh - ch) { y = sh - ch; }
	if (y < 0) { y = sh - ch; }
	if (labs(y - top) <= 1)
	{
		KillSmoothScroll();
		return EvalBoolOk(L"pcr.scrollTo(" + std::to_wstring((long long)y) + L", 0)");
	}
	pcrweb::Log(L"smooth start top=%ld sh=%ld ch=%ld y=%ld", top, sh, ch, y);
	smoothTarget_ = y;
	smoothActive_ = true;
	::SetTimer(GetSafeHwnd(), PCR_TIMER_SMOOTH, 10, NULL);
	return TRUE;
}

void CCustomDHtmlDialog::KillSmoothScroll()
{
	smoothActive_ = false;
	::KillTimer(GetSafeHwnd(), PCR_TIMER_SMOOTH);
}

BOOL CCustomDHtmlDialog::ScrollToBottomBy(long y)
{
	long top = 0, sh = 0, ch = 0;
	if (!GetScrollParam(top, sh, ch)) { return FALSE; }
	long rem = sh - ch - top;
	if (rem > 0)
	{
		custom_.scroll = true;
		//[pcr-fix] proportional step: the fixed configured delta (1px-era)
		//could not cross a big batch before the next poll arrived, and the
		//append cycle then restarted the crawl - perpetual catch-up on busy
		//threads. rem/6 per tick (never below the configured delta) keeps
		//small reveals smooth and converges on huge gaps within ~1s.
		long step = rem / 6;
		if (step < y) { step = y; }
		EvalFire(L"pcr.scrollBy(" + std::to_wstring((long long)step) + L")");
		return TRUE;
	}
	return FALSE;
}

// ---------------------------------------------------------------- dom

BOOL CCustomDHtmlDialog::RemoveClassName(const std::wstring& search)
{
	std::wstring r;
	std::wstring js = L"pcr.removeClassName(\"" + pcrweb::JsEscape(search) + L"\")";
	if (!Eval(js, &r)) { return FALSE; }
	return r != L"0" && !r.empty();
}

double CCustomDHtmlDialog::GetZoomFactor()
{
	// former: body rect physical width / offsetWidth logical width (= dpr * zoom)
	std::wstring r = EvalString(L"pcr.scale()");
	if (!r.empty()) {
		double v = wcstod(r.c_str(), NULL);
		if (v > 0) { scale_ = v; }
	}
	return scale_;
}

BOOL CCustomDHtmlDialog::SetZoomFactor(double factor)
{
	if (!controller_) { return FALSE; }
	HRESULT hrZ = E_FAIL;
	ICoreWebView2Controller* zcS = controller_;
	CallWeb([zcS, factor, &hrZ]() { if (zcS) { hrZ = zcS->put_ZoomFactor(factor); } });
	if (SUCCEEDED(hrZ)) {
		scale_ = 0; // refresh on next GetZoomFactor
		return TRUE;
	}
	return FALSE;
}

BOOL CCustomDHtmlDialog::GetBoundingClientRect(const PcrElement& el, CRect& rc)
{
	if (!el.valid()) { return FALSE; }
	// controller zoom is kept at 1.0; el rect is CSS px, multiply dpr for physical px
	double scale = ElementScale(el, 1.0);
	if (controller_) {
		double z = 1.0;
		HRESULT hrG = E_FAIL;
		ICoreWebView2Controller* zcG = controller_;
		CallWeb([zcG, &z, &hrG]() { if (zcG) { hrG = zcG->get_ZoomFactor(&z); } });
		if (SUCCEEDED(hrG) && z > 0) { scale = el.dpr * z; }
	}
	rc.left   = (LONG)llround(el.x * scale);
	rc.top    = (LONG)llround(el.y * scale);
	rc.right  = (LONG)llround((el.x + el.w) * scale);
	rc.bottom = (LONG)llround((el.y + el.h) * scale);
	return TRUE;
}

BOOL CCustomDHtmlDialog::GetBoundingClientZoomRect(const PcrElement& el, CRect& rc)
{
	return GetBoundingClientRect(el, rc);
}

BOOL CCustomDHtmlDialog::GetElementAt(const CPoint& screen, PcrElement& el)
{
	HWND hwnd = GetSafeBrowserHwnd();
	if (!hwnd || !::IsWindow(hwnd)) { return FALSE; }
	CPoint pt(screen);
	::ScreenToClient(hwnd, &pt);
	double scale = custom_.dpr * GetZoomFactor();
	if (scale <= 0) { scale = 1.0; }
	// pt is physical px; CSS px = physical / (dpr*zoom)
	double cssDpr = custom_.dpr > 0 ? custom_.dpr : 1.0;
	double zoom = 1.0;
	if (controller_) {
		ICoreWebView2Controller* zc = controller_;
		CallWeb([zc, &zoom]() { if (zc) { zc->get_ZoomFactor(&zoom); } });
	}
	double divisor = cssDpr * (zoom > 0 ? zoom : 1.0);
	if (divisor <= 0) { divisor = 1.0; }
	double x = pt.x / divisor, y = pt.y / divisor;
	std::wstring r;
	std::wstring js = L"pcr.hit(" + std::to_wstring((long long)llround(x)) + L"," + std::to_wstring((long long)llround(y)) + L")";
	if (!Eval(js, &r)) { return FALSE; }
	if (r == L"null" || r.empty()) { return FALSE; }
	ParseElement(r, el);
	return el.valid();
}

BOOL CCustomDHtmlDialog::GetElementById(const std::wstring& id, PcrElement& el)
{
	std::wstring r;
	std::wstring js = L"pcr.anchor(\"" + pcrweb::JsEscape(id) + L"\")";
	if (!Eval(js, &r)) { return FALSE; }
	if (r == L"null" || r.empty()) { return FALSE; }
	ParseElement(r, el);
	return el.valid();
}

BOOL CCustomDHtmlDialog::ScrollIntoViewId(const std::wstring& id)
{
	//[pcr-web] smooth: IE animated scrollIntoView (res anchor jumps)
	return EvalBoolOk(L"pcr.scrollIntoView(\"" + pcrweb::JsEscape(id) + L"\", 1)");
}

BOOL CCustomDHtmlDialog::HasResId(const std::wstring& id)
{
	//[pcr-next] existence probe for the roll-over continuation link resolution
	return EvalBoolOk(L"pcr.hasId(\"" + pcrweb::JsEscape(id) + L"\")");
}

std::wstring CCustomDHtmlDialog::resolveResAnchor(int num, const std::wstring& parentDispId)
{
	//[pcr-next] default: plain numbering (no concatenated document)
	(void)parentDispId;
	if (num <= 0) { return std::wstring(); }
	CString anchor;
	anchor.Format(L"res:%d", num);
	return anchor.GetString();
}

BOOL CCustomDHtmlDialog::IsTextArea(const CPoint& screen)
{
	// former behavior: any element hit inside the browser counts
	HWND hwnd = GetSafeBrowserHwnd();
	if (!hwnd || !::IsWindow(hwnd)) { return FALSE; }
	CPoint pt(screen);
	HWND hit = ::WindowFromPoint(pt);
	if (hit != hwnd) {
		// WebView2 child may be nested; accept any descendant of the dialog
		HWND top = ::GetAncestor(hit, GA_ROOT);
		if (top != GetSafeHwnd()) { return FALSE; }
	}
	PcrElement el;
	return GetElementAt(pt, el) ? TRUE : FALSE;
}

// ---------------------------------------------------------------- selection

BOOL CCustomDHtmlDialog::GetSelectedText(std::wstring& text)
{
	text = EvalString(L"pcr.selectText()");
	return TRUE;
}

BOOL CCustomDHtmlDialog::SelectAll()
{
	return EvalBoolOk(L"pcr.selectAll()");
}

BOOL CCustomDHtmlDialog::CopySelectedText()
{
	std::wstring text;
	if (!GetSelectedText(text) || text.empty()) { return FALSE; }
	return CopyText(text);
}

BOOL CCustomDHtmlDialog::CopyText(const std::wstring& text)
{
	if (OpenClipboard())
	{
		EmptyClipboard();
		size_t size = text.size() + 1;
		HGLOBAL hg = GlobalAlloc(GHND | GMEM_SHARE, sizeof(WCHAR) * size);
		LPWSTR mem = (LPWSTR)GlobalLock(hg);

		wcsncpy_s(mem, size, text.c_str(), _TRUNCATE);
		GlobalUnlock(hg);

		SetClipboardData(CF_UNICODETEXT, hg);

		CloseClipboard();
		return TRUE;
	}
	return FALSE;
}

BOOL CCustomDHtmlDialog::CopyAnchorHref(const PcrElement& el)
{
	if (el.href.empty()) { return FALSE; }
	return CopyText(el.href);
}

BOOL CCustomDHtmlDialog::GetAnchorHref(const PcrElement& el, std::wstring& href)
{
	if (el.href.empty()) { return FALSE; }
	href = el.href;
	return TRUE;
}

BOOL CCustomDHtmlDialog::OpenWebSearch()
{
	std::wstring str;
	if (!GetSelectedText(str) || str.empty()) { return FALSE; }

	std::wstring url = L"http://www.google.co.jp/search?q=" + utl::toUTF16(utl::urlencode(utl::toUTF8(str)));
	utl::selectExecute(gl_.value.detail.browser.def, gl_.value.detail.browser.web, url);
	return TRUE;
}

BOOL CCustomDHtmlDialog::IsEnableCommand(ULONG id)
{
	switch (id)
	{
	case OLECMDID_COPY:
	{
		std::wstring sel;
		GetSelectedText(sel);
		return sel.empty() ? FALSE : TRUE;
	}
	case OLECMDID_SELECTALL:
		return ready_ ? TRUE : FALSE;
	}
	return FALSE;
}

BOOL CCustomDHtmlDialog::GetSource(std::wstring& source)
{
	source = EvalString(L"pcr.source()", 10000);
	return !source.empty();
}

void CCustomDHtmlDialog::ChangeFocus()
{
	CWnd* wnd = GetFocus();
	if (wnd)
	{
		CIMEEdit::through() = true;
		wnd->SendMessage(WM_KILLFOCUS, NULL, 0);
		wnd->SendMessage(WM_SETFOCUS, NULL, 0);
		CIMEEdit::through() = false;
	}
}

// ---------------------------------------------------------------- search

BOOL CCustomDHtmlDialog::CreateBookmarks(const std::wstring& search, std::vector<std::wstring>& bookmarks)
{
	bookmarks.clear();
	std::wstring r = EvalString(L"pcr.find(\"" + pcrweb::JsEscape(search) + L"\")");
	int n = _wtoi(r.c_str());
	for (int i = 0; i < n; ++i) { bookmarks.push_back(std::to_wstring(i)); }
	return !bookmarks.empty();
}

BOOL CCustomDHtmlDialog::CreateBookmarkMap(const std::wstring& search, BookmarkMap& map)
{
	map.clear();
	std::vector<std::wstring> v;
	if (!CreateBookmarks(search, v)) { return FALSE; }
	int pos = 0;
	for (auto& k : v) { map.insert(std::make_pair(k, ++pos)); }
	return !map.empty();
}

BOOL CCustomDHtmlDialog::SearchNext(const std::wstring& search, bool next, size_t& pos, size_t& total)
{
	std::wstring r = EvalString(L"pcr.nav(\"" + pcrweb::JsEscape(search) + L"\"," + std::wstring(next ? L"1" : L"-1") + L")");
	double idx = 0, tot = 0;
	if (!pcrweb::JsonGetNum(r, L"idx", idx)) { return FALSE; }
	if (!pcrweb::JsonGetNum(r, L"total", tot)) { return FALSE; }
	if (idx <= 0 || tot <= 0) { return FALSE; }
	pos = (size_t)idx;
	total = (size_t)tot;
	return TRUE;
}

// incremental highlight (former IMarkupPointer based HighLight).
// count<0: all remaining from start. returns marked count.
int CCustomDHtmlDialog::HighlightMatches(const std::wstring& search, const std::wstring& styleAttr, int start, int count)
{
	std::wstring r = EvalString(
		L"pcr.mark(\"" + pcrweb::JsEscape(search) + L"\",\"" + pcrweb::JsEscape(styleAttr) +
		L"\"," + std::to_wstring(start) + L"," + std::to_wstring(count) + L")");
	double marked = 0;
	if (!pcrweb::JsonGetNum(r, L"marked", marked)) { return 0; }
	return (int)marked;
}

BOOL CCustomDHtmlDialog::UnhighlightMatches()
{
	return EvalBoolOk(L"pcr.unmark()");
}

BOOL CCustomDHtmlDialog::SearchParentIds(const std::wstring& search, const std::wstring& prefix, std::vector<std::wstring>& ids)
{
	ids.clear();
	std::wstring arr = EvalString(L"pcr.parentIds(\"" + pcrweb::JsEscape(search) + L"\",\"" + pcrweb::JsEscape(prefix) + L"\")");
	if (arr.empty()) { return FALSE; }
	// parse flat ["a","b"]
	size_t p = 0;
	while ((p = arr.find(L'\"', p)) != std::wstring::npos) {
		size_t q = arr.find(L'\"', p + 1);
		if (q == std::wstring::npos) { break; }
		std::wstring v = arr.substr(p + 1, q - p - 1);
		// unescape minimal
		std::wstring u;
		for (size_t i = 0; i < v.size(); ++i) {
			if (v[i] == L'\\' && i + 1 < v.size()) { ++i; u += v[i]; }
			else { u += v[i]; }
		}
		ids.push_back(u);
		p = q + 1;
	}
	return !ids.empty();
}
