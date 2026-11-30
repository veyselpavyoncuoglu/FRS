#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <objbase.h>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>
#include "update.h"
#include "util.h"
#include "domains.h"
#include "handles.h"

namespace upd {

	namespace os {

		namespace {

			bool g_upd = false;

			std::wstring wide(const std::string& s) {
				int n = MultiByteToWideChar(CP_UTF8,0,s.c_str(),(int)s.size(),nullptr,0);
				std::wstring w(n > 0 ? n : 0,L'\0');
				if (n > 0) MultiByteToWideChar(CP_UTF8,0,s.c_str(),(int)s.size(),&w[0],n);
				return w;
			}

			std::string sysErr(DWORD e) {
				switch (e) {
					case 12002: return "timed out";
					case 12007: return "no internet, or GitHub can't be found";
					case 12029: return "can't connect to GitHub";
					case 12030: return "the connection dropped";
					case 12175: return "secure connection failed";
					case ERROR_ACCESS_DENIED: return "access denied";
					case ERROR_SHARING_VIOLATION: return "the file is in use";
					case ERROR_DISK_FULL: return "the disk is full";
				}
				return "error " + std::to_string(e);
			}

			std::wstring exePath() {
				std::wstring p(MAX_PATH,L'\0');
				for (;;) {
					DWORD n = GetModuleFileNameW(nullptr,&p[0],(DWORD)p.size());
					if (!n) return L"";
					if (n < p.size()) {
						p.resize(n);
						return p;
					}
					p.resize(p.size() * 2);
				}
			}

			struct Http {
				HINTERNET s = nullptr,c = nullptr,r = nullptr;
				~Http() {
					if (r) WinHttpCloseHandle(r);
					if (c) WinHttpCloseHandle(c);
					if (s) WinHttpCloseHandle(s);
				}
			};

			// sends the GET, code is the HTTP status after redirects. HTTPS only outside a test build
			bool send(Http& h,const std::string& url,bool api,DWORD& code,std::string& err) {
				std::wstring w = wide(url);
				URL_COMPONENTS u = {};
				u.dwStructSize = sizeof(u);
				u.dwHostNameLength = u.dwUrlPathLength = u.dwExtraInfoLength = (DWORD)-1;
				if (!WinHttpCrackUrl(w.c_str(),(DWORD)w.size(),0,&u) || !u.dwHostNameLength) {
					err = "bad address";
					return false;
				}
				bool tls = u.nScheme == INTERNET_SCHEME_HTTPS;
				if (!tls && !util::testEnv("FRS_TEST_UPDAPI")) {
					err = "not an HTTPS address";
					return false;
				}
				std::wstring host(u.lpszHostName,u.dwHostNameLength),path(u.lpszUrlPath,u.dwUrlPathLength);
				if (u.lpszExtraInfo) path.append(u.lpszExtraInfo,u.dwExtraInfoLength);
				std::wstring ua = wide("FRS/" FRS_VER);
				h.s = WinHttpOpen(ua.c_str(),WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0);
				if (!h.s) h.s = WinHttpOpen(ua.c_str(),WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0);
				if (!h.s) {
					err = sysErr(GetLastError());
					return false;
				}
				WinHttpSetTimeouts(h.s,10000,15000,15000,30000);
				h.c = WinHttpConnect(h.s,host.c_str(),u.nPort,0);
				h.r = h.c ? WinHttpOpenRequest(h.c,L"GET",path.c_str(),nullptr,WINHTTP_NO_REFERER,WINHTTP_DEFAULT_ACCEPT_TYPES,tls ? WINHTTP_FLAG_SECURE : 0) : nullptr;
				if (!h.r) {
					err = sysErr(GetLastError());
					return false;
				}
				DWORD off = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
				WinHttpSetOption(h.r,WINHTTP_OPTION_DISABLE_FEATURE,&off,sizeof(off));
				const wchar_t* hd = api ? L"Accept: application/vnd.github+json\r\n" : WINHTTP_NO_ADDITIONAL_HEADERS;
				if (!WinHttpSendRequest(h.r,hd,api ? (DWORD)-1L : 0,WINHTTP_NO_REQUEST_DATA,0,0,0) || !WinHttpReceiveResponse(h.r,nullptr)) {
					err = sysErr(GetLastError());
					return false;
				}
				DWORD n = sizeof(code);
				code = 0;
				if (!WinHttpQueryHeaders(h.r,WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,WINHTTP_HEADER_NAME_BY_INDEX,&code,&n,WINHTTP_NO_HEADER_INDEX)) {
					err = sysErr(GetLastError());
					return false;
				}
				return true;
			}

			std::string httpErr(DWORD code) {
				if (code == 403 || code == 429) return "GitHub refused, too many requests from this network. It tries again later";
				if (code == 404) return "GitHub has no release of FRS";
				return "GitHub answered " + std::to_string(code);
			}

			std::wstring quote(const std::wstring& a) {
				if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
				std::wstring r = L"\"";
				size_t bs = 0;
				for (wchar_t ch : a) {
					if (ch == L'\\') {
						bs++;
						continue;
					}
					r.append(ch == L'"' ? bs * 2 + 1 : bs,L'\\');
					bs = 0;
					r += ch;
				}
				r.append(bs * 2,L'\\');
				return r + L"\"";
			}

			// this FRS's switches for the new one, -minimized and an old -updated left out, then -updated pid:start
			std::wstring nextArgs() {
				std::wstring r;
				int n = 0;
				LPWSTR* av = CommandLineToArgvW(GetCommandLineW(),&n);
				for (int i = 1; av && i < n; i++) {
					std::wstring a = av[i];
					for (auto& ch : a) ch = towlower(ch);
					if (a == L"-minimized" || a == L"/minimized") continue;
					if (a == L"-updated" || a == L"/updated") {
						i++;
						continue;
					}
					r += quote(av[i]) + L" ";
				}
				if (av) LocalFree(av);
				FILETIME c,e,k,u;
				GetProcessTimes(GetCurrentProcess(),&c,&e,&k,&u);
				unsigned long long st = (unsigned long long)c.dwHighDateTime << 32 | c.dwLowDateTime;
				return r + L"-updated " + std::to_wstring(GetCurrentProcessId()) + L":" + std::to_wstring(st);
			}

			// renames the file behind f, the one FRS wrote and checked, nothing else can swap it in between
			bool renameTo(HANDLE f,const std::wstring& to) {
				std::vector<char> b(sizeof(FILE_RENAME_INFO) + to.size() * sizeof(wchar_t));
				auto ri = (FILE_RENAME_INFO*)b.data();
				ri->ReplaceIfExists = FALSE;
				ri->RootDirectory = nullptr;
				ri->FileNameLength = (DWORD)(to.size() * sizeof(wchar_t));
				memcpy(ri->FileName,to.c_str(),ri->FileNameLength);
				return SetFileInformationByHandle(f,FileRenameInfo,ri,(DWORD)b.size()) != 0;
			}

			void dropFile(HANDLE f) {
				FILE_DISPOSITION_INFO di = {TRUE};
				SetFileInformationByHandle(f,FileDispositionInfo,&di,sizeof(di));
				CloseHandle(f);
			}

			struct Sha {
				BCRYPT_ALG_HANDLE a = nullptr;
				BCRYPT_HASH_HANDLE h = nullptr;
				bool ok = false;
				Sha() { ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&a,BCRYPT_SHA256_ALGORITHM,nullptr,0)) && BCRYPT_SUCCESS(BCryptCreateHash(a,&h,nullptr,0,nullptr,0,0)); }
				~Sha() {
					if (h) BCryptDestroyHash(h);
					if (a) BCryptCloseAlgorithmProvider(a,0);
				}
				void add(const char* p,DWORD n) { ok = ok && BCRYPT_SUCCESS(BCryptHashData(h,(PUCHAR)p,n,0)); }
				std::string hex() {
					unsigned char d[32];
					if (!ok || !BCRYPT_SUCCESS(BCryptFinishHash(h,d,32,0))) return "";
					char s[65];
					for (int i = 0; i < 32; i++) snprintf(s + i * 2,3,"%02x",d[i]);
					return s;
				}
			};

			// the download into f, sha256 of what was written
			std::string fetch(HANDLE f,const std::string& url,uint64_t size,std::string& sum,task::T& t) {
				Http h;
				DWORD code = 0;
				std::string err;
				if (!send(h,url,false,code,err)) return "download : " + err;
				if (code != 200) return "download : " + httpErr(code);
				Sha sha;
				if (!sha.ok) return "SHA-256 is not available";
				std::vector<char> buf(1 << 16);
				uint64_t got = 0;
				char head[2] = {0,0};
				for (;;) {
					if (t.cancel) return "cancelled";
					DWORD n = 0,w = 0;
					if (!WinHttpReadData(h.r,buf.data(),(DWORD)buf.size(),&n)) return "download : " + sysErr(GetLastError());
					if (!n) break;
					if (got + n > size) return "the download is bigger than GitHub said";
					if (!WriteFile(f,buf.data(),n,&w,nullptr) || w != n) return "can't write next to FRS.exe (" + sysErr(GetLastError()) + ")";
					sha.add(buf.data(),n);
					for (DWORD i = 0; got + i < 2 && i < n; i++) head[got + i] = buf[i];
					got += n;
					t.prog = (float)((double)got / (double)size * 0.95);
				}
				if (got != size) return "the download has " + util::count(got) + " bytes, GitHub said " + util::count(size);
				if (head[0] != 'M' || head[1] != 'Z') return "the download is not a Windows program";
				if (!FlushFileBuffers(f)) return "can't write next to FRS.exe (" + sysErr(GetLastError()) + ")";
				sum = sha.hex();
				return "";
			}

		}

		bool get(const std::string& url,std::string& body,std::string& err) {
			Http h;
			DWORD code = 0;
			body.clear();
			if (!send(h,url,true,code,err)) return false;
			if (code != 200) {
				err = httpErr(code);
				return false;
			}
			std::vector<char> buf(1 << 16);
			for (;;) {
				DWORD n = 0;
				if (!WinHttpReadData(h.r,buf.data(),(DWORD)buf.size(),&n)) {
					err = sysErr(GetLastError());
					return false;
				}
				if (!n) return true;
				if (body.size() + n > (4u << 20)) {
					err = "GitHub's answer is too big";
					return false;
				}
				body.append(buf.data(),n);
			}
		}

		bool canInstall() { return true; }

		std::string install(const std::string& url,uint64_t size,const std::string& sha,task::T& t) {
			std::wstring exe = exePath();
			if (exe.empty()) return "can't find FRS.exe";
			std::wstring neu = exe + L".new",old = exe + L".old";
			// no one else can write, rename or delete it while it is open
			HANDLE f = CreateFileW(neu.c_str(),GENERIC_READ | GENERIC_WRITE | DELETE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
			if (f == INVALID_HANDLE_VALUE) return "can't write next to FRS.exe (" + sysErr(GetLastError()) + ")";
			std::string sum,r = fetch(f,url,size,sum,t);
			if (r.empty() && sum != sha) r = "the download does not match GitHub's SHA-256, it is damaged";
			// a clean step or a handle swap can't be stopped halfway, closing FRS would wait for it or cut it off
			for (int i = 0; r.empty() && (appCleaning() || handles::busy()); i++) {
				if (t.cancel) r = "cancelled";
				else if (i >= 600) r = "a clean or a handle swap still runs after 60 s, try again when it is done";
				else Sleep(100);
			}
			if (r.empty() && t.cancel) r = "cancelled";
			if (!r.empty()) {
				dropFile(f);
				return r;
			}
			t.prog = 1.0f;
			// another FRS with Allow more than one runs from it
			if (GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES && !DeleteFileW(old.c_str())) {
				dropFile(f);
				return "FRS.exe.old from the last update is still in use, close the other FRS and try again";
			}
			// a running exe can be renamed but not replaced
			if (!MoveFileExW(exe.c_str(),old.c_str(),0)) {
				DWORD e = GetLastError();
				dropFile(f);
				return "can't rename FRS.exe (" + sysErr(e) + ")";
			}
			if (!renameTo(f,exe)) {
				DWORD e = GetLastError();
				MoveFileExW(old.c_str(),exe.c_str(),0);
				dropFile(f);
				return "can't put the new FRS.exe in place (" + sysErr(e) + "), the old one is back";
			}
			CloseHandle(f);
			// a test build pretends to be an older version through this, the new one is what it is
			if (util::testEnv("FRS_TEST_UPDVER")) SetEnvironmentVariableW(L"FRS_TEST_UPDVER",nullptr);
			std::wstring args = nextArgs();
			std::wstring dir(MAX_PATH,L'\0');
			dir.resize(GetCurrentDirectoryW((DWORD)dir.size(),&dir[0]));
			SHELLEXECUTEINFOW si = {};
			si.cbSize = sizeof(si);
			si.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
			si.lpVerb = L"open";
			si.lpFile = exe.c_str();
			si.lpParameters = args.c_str();
			si.lpDirectory = dir.empty() || dir.size() >= MAX_PATH ? nullptr : dir.c_str();
			si.nShow = SW_SHOWNORMAL;
			// ShellExecuteEx wants COM on its thread, this task thread is new
			HRESULT co = CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
			BOOL ok = ShellExecuteExW(&si);
			DWORD e = GetLastError();
			if (SUCCEEDED(co)) CoUninitialize();
			if (!ok) {
				MoveFileExW(old.c_str(),exe.c_str(),MOVEFILE_REPLACE_EXISTING);
				return "can't start the new FRS.exe (" + sysErr(e) + "), the old one is back";
			}
			return "ok";
		}

		void quit() { surf::quit(); }

		void flash() {
			if (util::testEnv("FRS_TEST_NOACTIVATE")) return;
			EnumThreadWindows(GetCurrentThreadId(),[](HWND w,LPARAM) -> BOOL {
				wchar_t c[8] = L"";
				if (!GetClassNameW(w,c,8) || wcscmp(c,L"FRS")) return TRUE;
				if (IsWindowVisible(w) && GetForegroundWindow() != w) {
					FLASHWINFO fi = {sizeof(fi),w,FLASHW_TRAY | FLASHW_TIMERNOFG,0,0};
					FlashWindowEx(&fi);
				}
				return FALSE;
			},0);
		}

		void cleanup() {
			std::wstring exe = exePath();
			if (exe.empty()) return;
			DeleteFileW((exe + L".old").c_str());
			DeleteFileW((exe + L".new").c_str());
		}

		void waitOld(const std::vector<std::string>& args) {
			for (size_t i = 0; i < args.size(); i++) {
				std::string a = util::lower(args[i]);
				if (a != "-updated" && a != "/updated") continue;
				g_upd = true;
				unsigned long pid = 0;
				unsigned long long st = 0;
				if (i + 1 >= args.size() || sscanf(args[i + 1].c_str(),"%lu:%llu",&pid,&st) != 2) return;
				HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid);
				if (!h) return;
				// the pid alone could be someone else's by now
				FILETIME c,e,k,u;
				if (GetProcessTimes(h,&c,&e,&k,&u) && ((unsigned long long)c.dwHighDateTime << 32 | c.dwLowDateTime) == st) WaitForSingleObject(h,60000);
				CloseHandle(h);
				return;
			}
		}

		bool updated() { return g_upd; }

	}

}
#endif
