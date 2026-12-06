// BrowserDlg.cpp : implementation file
//[pcr-web] WebView2 based implementation

#include "stdafx.h"
#include "PCRPlayer.h"
#include "BrowserDlg.h"
#include "DHtmlUtl.h"
#include "PcrWeb.h"

enum TIMER_ID {
	TIMER_ID_DAT,
	TIMER_ID_SCROLL,
	TIMER_ID_NEXT, //[pcr-next] B案 deferred roll-over continuation retry
};


// CBrowserDlg dialog

IMPLEMENT_DYNCREATE(CBrowserDlg, CCustomDHtmlDialog)

CBrowserDlg::CBrowserDlg(CWnd* pParent /*=NULL*/)
	: CCustomDHtmlDialog(IDD_BROWSER, /*IDR_HTML_BROWSER,*/ pParent)
	, popup_(this)
	, update_([](){})
{
	pcrweb::Log(L"CBrowserDlg ctor");
	gl_.callback.dat.push(this);
	pcrweb::Log(L"CBrowserDlg ctor done");
}

CBrowserDlg::~CBrowserDlg()
{
	gl_.callback.dat.pop(this);
}

void CBrowserDlg::startScroll()
{
	SetTimer(TIMER_ID_SCROLL, gl_.value.detail.scroll.interval, NULL);
	this_.scroll = true;
}

void CBrowserDlg::stopScroll()
{
	KillTimer(TIMER_ID_SCROLL);
	this_.scroll = false;
}

//[pcr-fix] live-apply option font changes to the open documents (see
// bbs::SkinFontLivePatch). Thread pane uses the thread skin; the hover
// popup uses the popup skin.
void CBrowserDlg::refreshSkinFont()
{
	bool has = ::IsWindow(GetSafeHwnd());
	bool rdy = IsWebReady();
	BOOL er = FALSE;
	std::wstring res_;
	if (has && rdy)
	{
		er = Eval(bbs::SkinFontLivePatch(gl_.value.detail.skin.thread), &res_);
	}
	pcrweb::Log(L"[skinfont] live thread pane hwnd=%d ready=%d eval=%d pt=%d res=%s",
		has, rdy, er, (int)gl_.value.detail.skin.thread.font.point, res_.c_str());
	std::wstring().swap(res_);
	popup_.refreshSkinFont();
}

//[pcr-hard] renderer auto-recover: force the rebuilt document through the
//full header-load path again (skin CSS + bridge wiring).
void CBrowserDlg::OnWebRecover()
{
	this_.header = false;
	this_.complete = false;
	this_.htry = 0;
	pcrweb::Log(L"recover: doc state reset t=%u", ::GetTickCount());
}

void CBrowserDlg::hidePopup()
{
	if (::IsWindow(popup_))
	{
		popup_.hide();
	}
}

void CBrowserDlg::autoScroll(bool latest)
{
	if (this_.init)
	{// new load
		if (this_.reset)
		{// reload
			if (this_.scroll)
			{// restore scroll state
				startScroll();
			}
		}
		else if (gl_.value.detail.scroll.init)
		{// on new load
			startScroll();
		}
	}
	else
	{
		if (this_.scroll || (latest && gl_.value.detail.scroll.latest))
		{// was scrolling / new posts fetched
			startScroll();
		}
	}
}

void CBrowserDlg::DoDataExchange(CDataExchange* pDX)
{
	CCustomDHtmlDialog::DoDataExchange(pDX);
}

BEGIN_MESSAGE_MAP(CBrowserDlg, CCustomDHtmlDialog)
	ON_WM_SIZE()
	ON_COMMAND(IDM_UPDATE_RES_END, &CBrowserDlg::OnCallbackDat)
	ON_WM_MOUSEMOVE()
	ON_WM_MOUSELEAVE()
	ON_WM_DESTROY()
	ON_WM_TIMER()
	ON_WM_ERASEBKGND()
END_MESSAGE_MAP()

// CBrowserDlg message handlers


BOOL CBrowserDlg::OnInitDialog()
{
	pcrweb::Log(L"BrowserDlg::OnInitDialog tid=%u hwnd=%p", ::GetCurrentThreadId(), (void*)GetSafeHwnd());
	CCustomDHtmlDialog::OnInitDialog();

	return TRUE;
}


void CBrowserDlg::OnDocumentComplete(const std::wstring& url)
{
	pcrweb::Log(L"BrowserDlg doccomplete header=%d", (int)this_.header);
	CCustomDHtmlDialog::OnDocumentComplete(url);

	if (!this_.header)
	{// load header after resource load
		// browser window hook
		utl::BrowserHook::Subclass(GetSafeBrowserHwnd(), GetSafeHwnd());

		bbs::BBSSkin skin(gl_.value.detail.skin.thread);
		std::wstring html = skin.header(gl_.html.header);
		//[pcr-hard] LoadFromString can be refused by the Eval reentrancy
		//guard. Never latch header=true over an unwritten document - retry
		//via a fresh WM_PCR_DOC, bounded (blank pane beats freeze/crash).
		if (LoadFromString(html))
		{
			this_.header = true;
		}
		else if (this_.htry++ < 5)
		{
			pcrweb::Log(L"hdr load refused, retry #%d", this_.htry);
			::PostMessageW(GetSafeHwnd(), WM_PCR_DOC, 0, 0);
		}
	}
	else
	{// process Dat after new load
		{
			std::wstring probe;
			Eval(L"(function(){var s=document.querySelectorAll('style');var f=s.length?s[s.length-1].textContent.replace(/\\s+/g,' ').slice(0,140):'nostyle';var t=document.querySelector('table');var th=t?t.getBoundingClientRect().height:-1;var lh=getComputedStyle(document.body).lineHeight;return f+' @ body='+getComputedStyle(document.body).fontSize+' tblH='+th+' lh='+lh+' dpr='+devicePixelRatio;})()", &probe, 3000);
			pcrweb::Log(L"[skinfont] cssprobe: %s", probe.c_str());
		}
		this_.complete = true;
		if (this_.callback)
		{
			this_.callback = false;
			OnCallbackDat();
		}
	}
}


HRESULT CBrowserDlg::OnBrowserKey(MSG& msg)
{
	switch (msg.message)
	{
	case WM_KEYDOWN:
	case WM_SYSKEYDOWN:
		if (msg.wParam == VK_F5)
		{// refresh
			if (gl_.value.detail.scroll.refresh)
			{
				startScroll();
			}
			gl_.bbs.refresh();
			return S_OK;
		}
		else if (GetKeyState(VK_CONTROL) & 0x8000)
		{
			switch (msg.wParam)
			{
			case L'F':// search
				AfxGetMainWnd()->SendMessage(WM_COMMAND, IDM_CONTEXT_SEARCH);
				return S_OK;
			case L'A':// select all
				SelectAll();
				return S_OK;
			case L'C':// copy
				CopySelectedText();
				return S_OK;
			}
		}

		{
			CMainDlg *wnd = (CMainDlg *)AfxGetMainWnd();
			if (wnd)
			{
				wnd->PostMessage(msg.message, msg.wParam, msg.lParam);
				return S_OK;
			}
		}
	}
	return S_FALSE;
}

HRESULT CBrowserDlg::OnBrowserContext(DWORD menuID, POINT* ppt, const PcrElement& el)
{
	std::wstring url;
	if (!gl_.bbs.getURL(url))
	{
		gl_.bbs.getSourceURL(url);
	}
	return utl::ContextMenu::show(this, menuID, ppt, el, 0, true, url);
}

void CBrowserDlg::OnSize(UINT nType, int cx, int cy)
{
	if (StoreScroll())
	{
		CCustomDHtmlDialog::OnSize(nType, cx, cy);
		RestoreScroll(FALSE);
		return;
	}

	CCustomDHtmlDialog::OnSize(nType, cx, cy);
}


void CBrowserDlg::OnCallbackDat()
{
	if (!this_.complete)
	{
		this_.callback = true;
		return;
	}

	KillTimer(TIMER_ID_DAT);
	KillTimer(TIMER_ID_SCROLL);

	if (!IsWebReady()) { return; }

	if (!gl_.bbs.isThread())
	{// board URL
		this_.pos = 0;
		bbs::BBSSkin skin(gl_.value.detail.skin.thread);
		std::wstring header = skin.header(gl_.html.header);
		LoadFromString(header);
		return;
	}

	this_.time = GetTickCount();

	std::vector<bbs::ResInfo> dat;
	bool init = true;
	bool moved = false;
	if (!gl_.bbs.getDat(dat, init, moved)) { return; }
	if (init) { pcrweb::Log(L"[pcr-next] view init size=%d moved=%d complete=%d datsz=%d url=%.40s", (int)dat.size(), (int)moved, (int)this_.complete, (int)this_.dat.size(), this_.url.c_str()); } //[pcr-diag]

	//[pcr-fix] B案: while a roll-over continuation is deferred the document still
	//shows the PREVIOUS thread, so a normal new-res poll must not draw into it
	//(that would append the new thread's posts to the old list out of order).
	if (!this_.pendingUrl.empty() && !init)
	{
		pcrweb::Log(L"[pcr-next] callback held (continuation deferred) size=%d", (int)dat.size());
		return;
	}

	if (init)
	{// new load
		StoreScroll();

		//[pcr-next] automatic roll-over move: like the IE-era behavior keep the
		//document and append the new thread below a separator. Requires an
		//actually-changing thread URL and posts already on screen; when the
		//separator write is refused fall back to the normal reload below.
		if (moved && this_.complete && !this_.dat.empty() && !this_.url.empty())
		{
			std::wstring urlx;
			if (gl_.bbs.getThreadURL(urlx) && this_.url != urlx)
			{
				pcrweb::Log(L"[pcr-next] continuation attempt url=%.60s", urlx.c_str()); //[pcr-diag]
				if (nextThreadSeparator(urlx))
				{
					continuationCommit(urlx, dat);
					return;
				}
				//[pcr-fix] B案: the separator write is refused by the Eval reentry guard
				//while an outer Eval (new-post append, scroll poll) holds the pump.
				//Falling through to the full reload here REPLACED the document, so the
				//previous thread vanished (reported: "after the auto move only the new
				//thread's res 1 is shown"). Hold the new posts and retry on a free slot.
				if (EvalWasRefused())
				{
					this_.pendingUrl = urlx;
					this_.pendingDat.swap(dat);
					this_.pendingTick = GetTickCount();
					SetTimer(TIMER_ID_NEXT, 200, NULL);
					pcrweb::Log(L"[pcr-next] continuation deferred (eval refused) held=%d", (int)this_.pendingDat.size());
					return;
				}
				pcrweb::Log(L"[pcr-next] separator failed (not reentry) -> full reload");
			}
		}

		this_.reset = false;
		std::wstring url;
		if (gl_.bbs.getThreadURL(url))
		{
			if (!this_.url.empty() && this_.url == url)
			{
				this_.reset = true;
			}
			else
			{
				this_.url = url;
			}
		}

		//[pcr-next] a full (re)load rewrites the document: the concatenated
		//thread history and the display-number offset are gone.
		this_.resHist.clear();
		this_.resBase = 0;

		this_.pos = 0;
		bbs::BBSSkin skin(gl_.value.detail.skin.thread);
		std::wstring header = skin.header(gl_.html.header);
		{
			//[pcr-dbg] dump substituted header head + cfg font
			auto& f = gl_.value.detail.skin.thread.font;
			pcrweb::Log(L"[skinfont] hdrbuild url=%.70s cfg=%d/%d head=%.160s",
				url.c_str(), f.point, f.pixel, std::wstring(header.substr(0,300)).c_str());
		}
		LoadFromString(header + L"\r\n");

		int def = gl_.value.detail.board.def;
		if (def == 0 || (int)dat.size() - def <= 0)
		{
			this_.pos = 0;
			this_.first = false;
		}
		else
		{
			this_.pos = dat.size() - def;
			this_.first = true;
		}
	}
	else
	{// load remaining posts
		//[pcr-web] capture the position BEFORE the append. createRes() ends in
		//RestoreScroll(), which decides "follow to bottom" from custom_; with a
		//smooth restore it used to save the mid-animation position afterwards,
		//which permanently pinned RestoreScroll to the "restore top" branch and
		//new posts stopped scrolling. IE was instant, so the order never showed.
		StoreScroll();

		//[pcr-fix] the "new posts fetched" flag has to be captured BEFORE
		//createRes() advances pos; after it, pos==dat.size() and the flag was
		//always false, so autoScroll(latest) never resumed the follow crawl
		//(scroll.latest=true in the config was dead here even in the IE build -
		//IE-era reveals rode the reload cycles instead).
		this_.newres = (this_.pos > 0 && dat.size() > this_.pos);

		createRes();

		StoreScroll();

		// rewrite new posts to normal posts
		RemoveClassName(L"new");
	}

	this_.init = init;
	bool latest = false;
	if (this_.pos > 0 && dat.size() > this_.pos)
	{// update past ID post counts by new post IDs
		latest = true;
		std::unordered_set<std::wstring> set;
		for (auto it = dat.begin() + this_.pos; it != dat.end(); ++it)
		{
			if (it->total > 1 && set.find(it->id) == set.end())
			{
				set.insert(it->id);
				utl::refreshCounter(this, it->id, it->count, it->total);
			}
		}
	}

	this_.dat.swap(dat);

	if (createRes(gl_.value.detail.board.partial))
	{
		SetTimer(TIMER_ID_DAT, 0, NULL);
	}
	else
	{
		autoScroll(this_.newres);
		ChangeFocus();
	}
}

bool CBrowserDlg::nextThreadSeparator(const std::wstring& url)
{
	//[pcr-next] separator line shown where an automatic roll-over happened
	std::wstring title;
	gl_.bbs.getThreadTitle(title);
	std::wstring esc, tesc;
	for (size_t i = 0; i < url.size(); ++i)
	{
		if (url[i] == L'&') { esc += L"&amp;"; }
		else if (url[i] == L'"') { esc += L"&quot;"; }
		else { esc += url[i]; }
	}
	for (size_t i = 0; i < title.size(); ++i)
	{
		if (title[i] == L'&') { tesc += L"&amp;"; }
		else if (title[i] == L'<') { tesc += L"&lt;"; }
		else if (title[i] == L'>') { tesc += L"&gt;"; }
		else { tesc += title[i]; }
	}
	std::wstring html = L"<div style=\"margin:10px 2px;padding:4px 6px;border-top:2px double #999;border-bottom:2px double #999;text-align:center;\"><b>\u25c6 \u6b21\u306e\u30b9\u30ec\u306b\u79fb\u52d5\uff1a<a href=\"" + esc + L"\">" + tesc + L"</a></b></div>\r\n";
	return AppendDocument(html) ? true : false;
}

//[pcr-next] B案: commit a roll-over continuation once the separator is on screen
//(the new thread's posts continue below it in the SAME document).
//Split out of OnCallbackDat so the deferred (Eval-refused) retry can reuse it.
void CBrowserDlg::continuationCommit(const std::wstring& url, std::vector<bbs::ResInfo>& dat)
{
	this_.pendingUrl.clear();
	this_.pendingDat.clear();
	KillTimer(TIMER_ID_NEXT);

	this_.resHist.push_back(std::make_pair(this_.resBase, (LONG)this_.dat.size()));
	this_.resBase += (LONG)this_.dat.size();
	this_.url = url;
	this_.reset = false;
	this_.pos = 0;
	this_.first = false;
	this_.newres = !dat.empty();
	this_.init = false;
	RemoveClassName(L"new");
	this_.dat.swap(dat);
	if (createRes(gl_.value.detail.board.partial))
	{
		SetTimer(TIMER_ID_DAT, 0, NULL);
	}
	else
	{
		autoScroll(this_.newres);
		ChangeFocus();
	}
}

std::wstring CBrowserDlg::resolveResAnchor(int num, const std::wstring& parentDispId)
{
	if (num <= 0) { return std::wstring(); }
	if (this_.resBase == 0)
	{
		CString anchor;
		anchor.Format(L"res:%d", num);
		return anchor.GetString();
	}
	//[pcr-next] concatenated roll-over document: pick a display ID that exists,
	//preferring the thread the clicked post itself lives in (parent res id).
	std::vector<std::pair<LONG, LONG> > hist = this_.resHist;
	hist.push_back(std::make_pair(this_.resBase, (LONG)this_.dat.size()));
	LONG parent = 0;
	if (parentDispId.size() > 4) { parent = (LONG)wcstol(parentDispId.c_str() + 4, NULL, 10); }
	if (parent > 0)
	{
		for (int t = (int)hist.size() - 1; t >= 0; --t)
		{
			LONG local = parent - hist[t].first;
			if (local >= 1 && local <= hist[t].second)
			{
				CString cand;
				cand.Format(L"res:%d", (int)(hist[t].first + num));
				if (HasResId(cand.GetString())) { return cand.GetString(); }
				break;
			}
		}
	}
	for (int t = (int)hist.size() - 1; t >= 0; --t)
	{
		if (num >= 1 && num <= hist[t].second)
		{
			CString cand;
			cand.Format(L"res:%d", (int)(hist[t].first + num));
			if (HasResId(cand.GetString())) { return cand.GetString(); }
		}
	}
	return std::wstring();
}

void CBrowserDlg::OnTimer(UINT_PTR nIDEvent)
{
	switch (nIDEvent)
	{
	case TIMER_ID_DAT:
		{
			if (!createRes(gl_.value.detail.board.partial))
			{
				KillTimer(TIMER_ID_DAT);
				//[pcr-web] keep fetched-new-posts flag across chunked createRes
				autoScroll(this_.newres);
				ChangeFocus();
			}
			break;
		}
	case TIMER_ID_SCROLL:
		{
			if (!ScrollToBottomBy(gl_.value.detail.scroll.delta))
			{
				if (EvalWasRefused()) { break; } //[pcr-fix] transient reentry refusal is NOT 'reached bottom': keep crawling (was dying after 1px = 'barely scrolls' for new posts)
				if (gl_.value.detail.scroll.last)
				{
					stopScroll();
				}
			}
			break;
		}
	case TIMER_ID_NEXT:
		{
			//[pcr-next] B案: retry a roll-over continuation whose separator write was
			//refused by the Eval reentry guard. Bounded (5 s): give up -> full reload.
			if (this_.pendingUrl.empty()) { KillTimer(TIMER_ID_NEXT); break; }
			DWORD waited = GetTickCount() - this_.pendingTick;
			if (waited > 5000)
			{
				pcrweb::Log(L"[pcr-next] continuation gave up after %u ms -> full reload", (unsigned)waited);
				this_.pendingUrl.clear();
				this_.pendingDat.clear();
				KillTimer(TIMER_ID_NEXT);
				OnCallbackDat();
				break;
			}
			if (!IsWebReady() || !this_.complete || this_.dat.empty()) { break; }
			std::wstring url = this_.pendingUrl;
			std::vector<bbs::ResInfo> dat;
			dat.swap(this_.pendingDat);
			if (nextThreadSeparator(url))
			{
				pcrweb::Log(L"[pcr-next] continuation committed after %u ms", (unsigned)waited);
				continuationCommit(url, dat);
			}
			else
			{
				this_.pendingDat.swap(dat); //[pcr-fix] keep holding the posts for the next tick
				if (!EvalWasRefused())
				{
					pcrweb::Log(L"[pcr-next] separator failed (not reentry) -> full reload");
					this_.pendingUrl.clear();
					this_.pendingDat.clear();
					KillTimer(TIMER_ID_NEXT);
					OnCallbackDat();
				}
			}
			break;
		}
	}
	CCustomDHtmlDialog::OnTimer(nIDEvent);
}

HRESULT CBrowserDlg::OnAnchorMouseClick(const PcrElement& el)
{
	if (!el.valid()) { return S_OK; }

	bbs::URIConvert cnv;
	bbs::URIConvert::Result res;
	if (cnv(el.cls, res))
	{
		if (res.anchor.matched)
		{
			//[pcr-next] resolve against the concatenated roll-over document
			std::wstring anchor = resolveResAnchor(res.anchor.value.first, el.pres);
			if (!anchor.empty()) { ScrollIntoViewId(anchor.c_str()); }
		}
		else if (res.id.matched)
		{
		}
		else if (res.ref.matched)
		{
		}
		else if (res.http.matched)
		{
		}
	}
	else
	{
		if (!el.href.empty())
		{
			utl::selectExecute(gl_.value.detail.browser.def, gl_.value.detail.browser.web, el.href);
		}
	}
	return S_OK;
}

HRESULT CBrowserDlg::OnAnchorMouseOver(const PcrElement& el)
{
	if (!el.valid()) { return S_OK; }

	//[pcr-fix] the bridge is live in two script worlds (AddScript isolated +
	// host main-world re-eval) -> duplicate events; collapse identical anchors.
	{
		static std::wstring s_last;
		static ULONGLONG s_tick = 0;
		ULONGLONG now = ::GetTickCount64();
		std::wstring key = el.cls + L"|" + el.text.substr(0, 40);
		if (key == s_last && now - s_tick < 600) { return S_OK; }
		s_last = key; s_tick = now;
	}

	if (GetKeyState(VK_LBUTTON) & 0x8000 || GetKeyState(VK_RBUTTON) & 0x8000)
	{
		return S_OK;
	}

	popup_.popup(el, gl_.value.detail.popup);

	return S_OK;
}

HRESULT CBrowserDlg::OnAnchorMouseOut(const PcrElement& el)
{
	el;	//[pcr-web] may be a bare out; hide decision is cursor-based
	//[pcr-web] IE ran the hide polling (popup_.onMouseMove) from the dialog's
	//WM_MOUSEMOVE; WebView2 child windows swallow mouse messages, so drive the
	//identical cursor-based hide decision from the bridge 'out' event instead.
	popup_.onMouseMove();
	return S_OK;
}

void CBrowserDlg::OnBrowserScroll(bool programmatic)
{
	//[pcr-web] former CCustomEventHandler onscroll sink
	if (programmatic)
	{
		if (custom_.scroll)
		{
			custom_.scroll = false;
		}
	}
	else if (this_.scroll && gl_.value.detail.scroll.manual)
	{
		stopScroll();
	}
}

void CBrowserDlg::OnMouseMove(UINT nFlags, CPoint point)
{
	popup_.onMouseMove();

	ClientToScreen(&point);
	(static_cast<CMainDlg*>(AfxGetMainWnd()))->ScreenToClient(&point);
	(static_cast<CMainDlg*>(AfxGetMainWnd()))->OnMouseMove(nFlags, point);
}

void CBrowserDlg::OnMouseLeave()
{
	popup_.onMouseLeave();

	CCustomDHtmlDialog::OnMouseLeave();
}

void CBrowserDlg::OnDestroy()
{
	utl::BrowserHook::Unsubclass(GetSafeBrowserHwnd());

	CCustomDHtmlDialog::OnDestroy();

	if (::IsWindow(popup_))
	{
		popup_.DestroyWindow();
	}
}


BOOL CBrowserDlg::OnEraseBkgnd(CDC* pDC)
{
	HWND hwnd = GetSafeBrowserHwnd();
	if (hwnd && ::IsWindow(hwnd))
	{
		::RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE);
	}
	return TRUE;
}
