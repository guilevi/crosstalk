/* crosstalk_sapi.dll - a SAPI 5 voice that speaks with macOS voices.
 *
 * An in-process text-to-speech engine: Wine's SAPI (which hosts engines but
 * brings none) hands it text, Crosstalk renders that on the Mac with the SAPI
 * voice chosen in its settings, and the audio goes back through SAPI to
 * wherever the program wants it, its own buffers included.
 *
 * regsvr32 registers one voice, "Crosstalk", for this DLL's architecture.
 *
 * Wine's SAPI leaves some of the engine-facing API as stubs. This uses only
 * ISpObjectToken::AddRef/Release and, on the site, GetActions, GetRate,
 * GetVolume and Write. */
#define COBJMACROS
#define INITGUID
#include "../common/crosstalk_client.h"

#include <sapi.h>
#include <olectl.h>
#include <stdlib.h>
#include <stdio.h>

/* ---- the engine interfaces, from sapiddk.h, which mingw lacks -------------- */

DEFINE_GUID(IID_ISpTTSEngine_, 0xa74d7c8e, 0x4cc5, 0x4f2f, 0xa6, 0xeb, 0x80, 0x4d, 0xee, 0x18, 0x50, 0x0e);
static const GUID wave_format = {0xc31adbae, 0x527f, 0x4ff5, {0xa2, 0x30, 0xf6, 0x2b, 0xb6, 0x1f, 0xf7, 0x0c}};

#define ACTION_ABORT 1 /* SPVES_ABORT */

typedef struct text_frag {
	struct text_frag *next;
	SPVSTATE state;
	const WCHAR *text;
	ULONG len;
	ULONG offset;
} text_frag;

typedef struct engine_site engine_site;
typedef struct {
	HRESULT(STDMETHODCALLTYPE *QueryInterface)(engine_site *, REFIID, void **);
	ULONG(STDMETHODCALLTYPE *AddRef)(engine_site *);
	ULONG(STDMETHODCALLTYPE *Release)(engine_site *);
	HRESULT(STDMETHODCALLTYPE *AddEvents)(engine_site *, const SPEVENT *, ULONG);
	HRESULT(STDMETHODCALLTYPE *GetEventInterest)(engine_site *, ULONGLONG *);
	DWORD(STDMETHODCALLTYPE *GetActions)(engine_site *);
	HRESULT(STDMETHODCALLTYPE *Write)(engine_site *, const void *, ULONG, ULONG *);
	HRESULT(STDMETHODCALLTYPE *GetRate)(engine_site *, LONG *);
	HRESULT(STDMETHODCALLTYPE *GetVolume)(engine_site *, USHORT *);
	HRESULT(STDMETHODCALLTYPE *GetSkipInfo)(engine_site *, int *, LONG *);
	HRESULT(STDMETHODCALLTYPE *CompleteSkip)(engine_site *, LONG);
} engine_site_vtbl;
struct engine_site { const engine_site_vtbl *v; };

typedef struct engine engine;
typedef struct {
	HRESULT(STDMETHODCALLTYPE *QueryInterface)(engine *, REFIID, void **);
	ULONG(STDMETHODCALLTYPE *AddRef)(engine *);
	ULONG(STDMETHODCALLTYPE *Release)(engine *);
	HRESULT(STDMETHODCALLTYPE *Speak)(engine *, DWORD, REFGUID, const WAVEFORMATEX *, const text_frag *, engine_site *);
	HRESULT(STDMETHODCALLTYPE *GetOutputFormat)(engine *, const GUID *, const WAVEFORMATEX *, GUID *, WAVEFORMATEX **);
} engine_vtbl;

/* ---- engine ------------------------------------------------------------------ */

/* {C02D16D4-62B4-486A-BDA6-D702D095272A} */
static const GUID CLSID_Crosstalk = {0xc02d16d4, 0x62b4, 0x486a, {0xbd, 0xa6, 0xd7, 0x02, 0xd0, 0x95, 0x27, 0x2a}};
#define CLSID_TEXT L"{C02D16D4-62B4-486A-BDA6-D702D095272A}"

static HINSTANCE instance;
static LONG objects;

struct engine {
	const engine_vtbl *v;
	ISpObjectWithToken with_token;
	LONG refs;
	ISpObjectToken *token;
	ct_conn conn;
};

static engine *from_with_token(ISpObjectWithToken *i) { return CONTAINING_RECORD(i, engine, with_token); }

static HRESULT STDMETHODCALLTYPE engine_QueryInterface(engine *e, REFIID iid, void **out) {
	if (!out) return E_POINTER;
	if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_ISpTTSEngine_)) *out = e;
	else if (IsEqualIID(iid, &IID_ISpObjectWithToken)) *out = &e->with_token;
	else {
		*out = NULL;
		return E_NOINTERFACE;
	}
	InterlockedIncrement(&e->refs);
	return S_OK;
}

static ULONG STDMETHODCALLTYPE engine_AddRef(engine *e) { return InterlockedIncrement(&e->refs); }

static ULONG STDMETHODCALLTYPE engine_Release(engine *e) {
	LONG n = InterlockedDecrement(&e->refs);
	if (n == 0) {
		if (e->token) ISpObjectToken_Release(e->token);
		ct_close(&e->conn);
		free(e);
		InterlockedDecrement(&objects);
	}
	return n;
}

struct output {
	engine_site *site;
	int volume; /* 0..100 */
	HRESULT hr;
};

/* Passes audio on to SAPI; returns FALSE to stop the render. */
static BOOL write_audio(void *ctx, short *samples, unsigned count) {
	struct output *o = ctx;
	unsigned i;
	if (o->site->v->GetActions(o->site) & ACTION_ABORT) return FALSE;
	if (o->volume < 100)
		for (i = 0; i < count; i++) samples[i] = (short)(samples[i] * o->volume / 100);
	/* Wine's resampler, used when a program wants another format, insists on
	 * somewhere to put the count. */
	ULONG written = 0;
	o->hr = o->site->v->Write(o->site, samples, count * sizeof *samples, &written);
	return SUCCEEDED(o->hr);
}

static BOOL write_silence(struct output *o, ULONG ms) {
	short zeros[CT_RENDER_RATE / 20];
	ULONGLONG left = (ULONGLONG)ms * CT_RENDER_RATE / 1000;
	while (left > 0) {
		unsigned n = left > ARRAYSIZE(zeros) ? ARRAYSIZE(zeros) : (unsigned)left;
		memset(zeros, 0, sizeof zeros);
		if (!write_audio(o, zeros, n)) return FALSE;
		left -= n;
	}
	return TRUE;
}

static HRESULT STDMETHODCALLTYPE engine_Speak(engine *e, DWORD flags, REFGUID format_id, const WAVEFORMATEX *format,
                                              const text_frag *frag, engine_site *site) {
	struct output o = {site, 100, S_OK};
	(void)flags; (void)format_id; (void)format;
	if (!frag || !site) return E_INVALIDARG;

	for (; frag; frag = frag->next) {
		LONG rate = 0;
		USHORT volume = 100;
		BOOL spell = frag->state.eAction == SPVA_SpellOut, ok;
		WCHAR *text;
		ULONG i, n = 0;

		if (site->v->GetActions(site) & ACTION_ABORT) return S_OK;
		site->v->GetRate(site, &rate);
		site->v->GetVolume(site, &volume);
		o.volume = (int)(volume * (frag->state.Volume > 100 ? 100 : frag->state.Volume) / 100);

		if (frag->state.eAction == SPVA_Silence) {
			if (!write_silence(&o, frag->state.SilenceMSecs)) return o.hr;
			continue;
		}
		if ((frag->state.eAction != SPVA_Speak && !spell) || !frag->text || !frag->len) continue;

		if (!(text = malloc((frag->len * 2 + 1) * sizeof *text))) return E_OUTOFMEMORY;
		for (i = 0; i < frag->len; i++) {
			text[n++] = frag->text[i];
			if (spell && !IS_HIGH_SURROGATE(frag->text[i])) text[n++] = ' ';
		}
		text[n] = 0;
		ok = ct_render(&e->conn, text, rate + frag->state.RateAdj, frag->state.PitchAdj.MiddleAdj, write_audio, &o);
		free(text);
		if (FAILED(o.hr)) return o.hr;
		/* Stopped on request, or Crosstalk is not running or could not speak it. */
		if (!ok) return site->v->GetActions(site) & ACTION_ABORT ? S_OK : E_FAIL;
	}
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE engine_GetOutputFormat(engine *e, const GUID *want_id, const WAVEFORMATEX *want,
                                                        GUID *id, WAVEFORMATEX **format) {
	WAVEFORMATEX *f;
	(void)e; (void)want_id; (void)want;
	if (!id || !format) return E_POINTER;
	if (!(f = CoTaskMemAlloc(sizeof *f))) return E_OUTOFMEMORY;
	f->wFormatTag = WAVE_FORMAT_PCM;
	f->nChannels = 1;
	f->nSamplesPerSec = CT_RENDER_RATE;
	f->wBitsPerSample = 16;
	f->nBlockAlign = 2;
	f->nAvgBytesPerSec = CT_RENDER_RATE * 2;
	f->cbSize = 0;
	*id = wave_format;
	*format = f;
	return S_OK;
}

static const engine_vtbl engine_methods = {
	engine_QueryInterface, engine_AddRef, engine_Release, engine_Speak, engine_GetOutputFormat,
};

static HRESULT STDMETHODCALLTYPE token_QueryInterface(ISpObjectWithToken *i, REFIID iid, void **out) {
	return engine_QueryInterface(from_with_token(i), iid, out);
}
static ULONG STDMETHODCALLTYPE token_AddRef(ISpObjectWithToken *i) { return engine_AddRef(from_with_token(i)); }
static ULONG STDMETHODCALLTYPE token_Release(ISpObjectWithToken *i) { return engine_Release(from_with_token(i)); }

static HRESULT STDMETHODCALLTYPE token_SetObjectToken(ISpObjectWithToken *i, ISpObjectToken *token) {
	engine *e = from_with_token(i);
	if (!token) return E_INVALIDARG;
	if (e->token) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
	ISpObjectToken_AddRef(token);
	e->token = token;
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE token_GetObjectToken(ISpObjectWithToken *i, ISpObjectToken **token) {
	engine *e = from_with_token(i);
	if (!token) return E_POINTER;
	*token = e->token;
	if (!e->token) return S_FALSE;
	ISpObjectToken_AddRef(e->token);
	return S_OK;
}

static ISpObjectWithTokenVtbl token_methods = {
	token_QueryInterface, token_AddRef, token_Release, token_SetObjectToken, token_GetObjectToken,
};

/* ---- class factory ------------------------------------------------------------- */

static HRESULT STDMETHODCALLTYPE factory_QueryInterface(IClassFactory *f, REFIID iid, void **out) {
	if (!out) return E_POINTER;
	*out = IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IClassFactory) ? f : NULL;
	return *out ? S_OK : E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE factory_AddRef(IClassFactory *f) { (void)f; return 2; }
static ULONG STDMETHODCALLTYPE factory_Release(IClassFactory *f) { (void)f; return 1; }

static HRESULT STDMETHODCALLTYPE factory_CreateInstance(IClassFactory *f, IUnknown *outer, REFIID iid, void **out) {
	WCHAR exe[MAX_PATH];
	char source[64] = "sapi";
	engine *e;
	HRESULT hr;
	(void)f;
	if (!out) return E_POINTER;
	*out = NULL;
	if (outer) return CLASS_E_NOAGGREGATION;
	if (!(e = calloc(1, sizeof *e))) return E_OUTOFMEMORY;
	/* Label speech with the program it came from, for the daemon's history. */
	if (GetModuleFileNameW(NULL, exe, MAX_PATH)) {
		const WCHAR *base = wcsrchr(exe, L'\\');
		snprintf(source, sizeof source, "sapi:%.56ls", base ? base + 1 : exe);
	}
	e->v = &engine_methods;
	e->with_token.lpVtbl = &token_methods;
	e->refs = 1;
	ct_init(&e->conn, source);
	InterlockedIncrement(&objects);
	hr = engine_QueryInterface(e, iid, out);
	engine_Release(e);
	return hr;
}

static HRESULT STDMETHODCALLTYPE factory_LockServer(IClassFactory *f, BOOL lock) {
	(void)f;
	if (lock) InterlockedIncrement(&objects);
	else InterlockedDecrement(&objects);
	return S_OK;
}

static IClassFactoryVtbl factory_methods = {
	factory_QueryInterface, factory_AddRef, factory_Release, factory_CreateInstance, factory_LockServer,
};
static IClassFactory factory = {&factory_methods};

HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **out) {
	if (!out) return E_POINTER;
	*out = NULL;
	if (!IsEqualCLSID(clsid, &CLSID_Crosstalk)) return CLASS_E_CLASSNOTAVAILABLE;
	return factory_QueryInterface(&factory, iid, out);
}

HRESULT WINAPI DllCanUnloadNow(void) { return objects ? S_FALSE : S_OK; }

/* ---- registration --------------------------------------------------------------- */

#define CLASS_KEY L"Software\\Classes\\CLSID\\" CLSID_TEXT
#define VOICE_KEY L"Software\\Microsoft\\Speech\\Voices\\Tokens\\Crosstalk"

static LSTATUS set(const WCHAR *key, const WCHAR *name, const WCHAR *value) {
	return RegSetKeyValueW(HKEY_LOCAL_MACHINE, key, name, REG_SZ, value, (DWORD)((wcslen(value) + 1) * sizeof *value));
}

HRESULT WINAPI DllUnregisterServer(void) {
	RegDeleteTreeW(HKEY_LOCAL_MACHINE, VOICE_KEY);
	RegDeleteTreeW(HKEY_LOCAL_MACHINE, CLASS_KEY);
	return S_OK;
}

HRESULT WINAPI DllRegisterServer(void) {
	/* 409 is US English: SAPI wants a fixed language for a voice, while this
	 * one speaks whatever language is chosen in Crosstalk. */
	static const struct { const WCHAR *key, *name, *value; } values[] = {
		{CLASS_KEY, NULL, L"Crosstalk SAPI voice"},
		{CLASS_KEY L"\\InprocServer32", L"ThreadingModel", L"Both"},
		{VOICE_KEY, NULL, L"Crosstalk"},
		{VOICE_KEY, L"409", L"Crosstalk"},
		{VOICE_KEY, L"CLSID", CLSID_TEXT},
		{VOICE_KEY L"\\Attributes", L"Name", L"Crosstalk"},
		{VOICE_KEY L"\\Attributes", L"Vendor", L"Crosstalk"},
		{VOICE_KEY L"\\Attributes", L"Language", L"409"},
		{VOICE_KEY L"\\Attributes", L"Gender", L"Neutral"},
		{VOICE_KEY L"\\Attributes", L"Age", L"Adult"},
	};
	WCHAR path[MAX_PATH];
	size_t i;
	if (!GetModuleFileNameW(instance, path, MAX_PATH) || set(CLASS_KEY L"\\InprocServer32", NULL, path)) return SELFREG_E_CLASS;
	for (i = 0; i < ARRAYSIZE(values); i++)
		if (set(values[i].key, values[i].name, values[i].value)) return SELFREG_E_CLASS;
	return S_OK;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved) {
	(void)reserved;
	if (reason == DLL_PROCESS_ATTACH) {
		instance = inst;
		DisableThreadLibraryCalls(inst);
	}
	return TRUE;
}
