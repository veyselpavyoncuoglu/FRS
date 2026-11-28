#ifdef _WIN32
#include "handles.h"
#include "nt.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace {

	using handles::Dead;
	using handles::Holder;
	using handles::Key;

	const ULONG CLS_HANDLES = 64;
	const ULONG ProcessImageFileName_ = 27;
	const ULONG ProcessBreakOnTermination_ = 29;
	const ULONG ProcessProtectionInformation_ = 61;
	const ULONG OBJ_PROTECT_CLOSE_ = 0x1,OBJ_INHERIT_ = 0x2;

	// SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX, phnt ntexapi.h
	struct HEX {
		PVOID Object;
		HANDLE UniqueProcessId,HandleValue;
		ACCESS_MASK GrantedAccess;
		USHORT CreatorBackTraceIndex,ObjectTypeIndex;
		ULONG HandleAttributes,Reserved;
	};

	// OBJECT_BASIC_INFORMATION
	struct OBI {
		ULONG Attributes;
		ACCESS_MASK GrantedAccess;
		ULONG HandleCount,PointerCount,PagedPoolCharge,NonPagedPoolCharge,Reserved[3],NameInfoSize,TypeInfoSize,SecurityDescriptorSize;
		LARGE_INTEGER CreationTime;
	};

#ifdef _WIN64
	static_assert(sizeof(HEX) == 40 && offsetof(HEX,ObjectTypeIndex) == 30 && offsetof(HEX,HandleAttributes) == 32,"HEX");
	static_assert(sizeof(OBI) == 56 && offsetof(OBI,GrantedAccess) == 4,"OBI");
#endif

	typedef nt::Status(NTAPI* DUP)(HANDLE,HANDLE,HANDLE,PHANDLE,ACCESS_MASK,ULONG,ULONG);
	typedef nt::Status(NTAPI* CMP)(HANDLE,HANDLE);
	typedef nt::Status(NTAPI* QO)(HANDLE,ULONG,PVOID,ULONG,PULONG);
	typedef nt::Status(NTAPI* QIP)(HANDLE,ULONG,PVOID,ULONG,PULONG);
	typedef BOOL(WINAPI* GPMP)(HANDLE,int,PVOID,SIZE_T);

	DUP dupFn() {
		static auto f = nt::fn<DUP>("NtDuplicateObject");
		return f;
	}

	struct Closer {
		HANDLE h;
		explicit Closer(HANDLE x) : h(x) {}
		~Closer() { if (h) CloseHandle(h); }
		Closer(const Closer&) = delete;
		Closer& operator=(const Closer&) = delete;
	};

	uint64_t ftOf(const FILETIME& f) { return ((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime; }

	uint64_t unixOf(uint64_t ft) {
		uint64_t s = ft / 10000000ULL;
		return s > 11644473600ULL ? s - 11644473600ULL : 0;
	}

	uint64_t nowUnix() {
		FILETIME f;
		GetSystemTimeAsFileTime(&f);
		return unixOf(ftOf(f));
	}

	bool startsI(const std::wstring& s,const std::wstring& pre) {
		return !pre.empty() && s.size() >= pre.size() && CompareStringOrdinal(s.data(),(int)pre.size(),pre.data(),(int)pre.size(),TRUE) == CSTR_EQUAL;
	}

	bool sameI(const std::wstring& a,const std::wstring& b) { return a.size() == b.size() && startsI(a,b); }

	std::wstring imagePath(HANDLE h) {
		std::vector<wchar_t> b(32768);
		DWORD n = (DWORD)b.size();
		if (!QueryFullProcessImageNameW(h,0,b.data(),&n)) return L"";
		return std::wstring(b.data(),n);
	}

	// \Device\HarddiskVolume3\...\x.exe. Unlike QueryFullProcessImageNameW it also works once the process ended
	std::wstring ntPath(HANDLE h) {
		static auto q = nt::fn<QIP>("NtQueryInformationProcess");
		std::vector<char> b(sizeof(nt::USTR) + 32768 * sizeof(wchar_t));
		if (!q || !nt::ok(q(h,ProcessImageFileName_,b.data(),(ULONG)b.size(),nullptr))) return L"";
		auto* u = (const nt::USTR*)b.data();
		const char* p = (const char*)u->Buffer;
		if (!u->Length || p < b.data() || p + u->Length > b.data() + b.size()) return L"";
		return std::wstring(u->Buffer,u->Length / sizeof(wchar_t));
	}

	std::string text(const std::wstring& w) { return util::safe(nt::utf8(w.data(),(int)w.size())); }

	std::string fileOf(const std::wstring& path) {
		size_t c = path.find_last_of(L"\\/");
		return text(c == std::wstring::npos ? path : path.substr(c + 1));
	}

	const std::wstring& winDir() {
		static const std::wstring w = [] {
			wchar_t b[MAX_PATH];
			UINT n = GetWindowsDirectoryW(b,MAX_PATH);
			if (!n || n >= MAX_PATH) return std::wstring();
			std::wstring s(b,n);
			if (s.back() != L'\\') s += L'\\';
			return s;
		}();
		return w;
	}

	// same call as for the ended processes it is compared with
	const std::wstring& selfPath() {
		static const std::wstring w = ntPath(GetCurrentProcess());
		return w;
	}

	std::string ntErr(const char* what,nt::Status st) {
		char b[160];
		snprintf(b,sizeof(b),"%s : failed (NTSTATUS 0x%08lX)%s",what,(unsigned long)st,st == nt::ACCESS_DENIED || st == nt::PRIVILEGE_NOT_HELD ? ", run FRS as administrator" : "");
		return b;
	}

	// the system handle list and the type index of process and thread handles, from FRS's own two
	std::string handleList(std::vector<char>& buf,const HEX*& ents,size_t& n,USHORT& tP,USHORT& tT) {
		uint32_t self = GetCurrentProcessId();
		HANDLE hp = OpenProcess(SYNCHRONIZE,FALSE,self);
		HANDLE ht = OpenThread(SYNCHRONIZE,FALSE,GetCurrentThreadId());
		Closer c1(hp),c2(ht);
		if (!hp || !ht) return "FRS could not open its own process and thread";
		nt::Status st = nt::querySys(CLS_HANDLES,buf);
		if (!nt::ok(st)) return ntErr("Handle list query",st);
		const size_t hdr = sizeof(ULONG_PTR) * 2;
		if (buf.size() < hdr) return "Handle list query : failed (short answer). Try again.";
		n = std::min((size_t)*(const ULONG_PTR*)buf.data(),(buf.size() - hdr) / sizeof(HEX));
		ents = (const HEX*)(buf.data() + hdr);
		int p = -1,t = -1;
		for (size_t i = 0; i < n && (p < 0 || t < 0); i++) {
			if ((uint32_t)(ULONG_PTR)ents[i].UniqueProcessId != self) continue;
			if (ents[i].HandleValue == hp) p = ents[i].ObjectTypeIndex;
			if (ents[i].HandleValue == ht) t = ents[i].ObjectTypeIndex;
		}
		if (p < 0 || t < 0 || p == t) return "FRS could not tell process and thread handles apart in the handle list";
		tP = (USHORT)p;
		tT = (USHORT)t;
		return "";
	}

	// what a process or thread handle points at. The peek has query and wait rights only
	struct Look {
		bool dead = false,thread = false;
		uint32_t pid = 0,tid = 0,code = 0;
		uint64_t start = 0,exit = 0;
		HANDLE peek = nullptr; // the caller closes it
	};

	bool look(HANDLE owner,HANDLE value,bool thread,Look& l) {
		ACCESS_MASK want = SYNCHRONIZE | (thread ? THREAD_QUERY_LIMITED_INFORMATION : PROCESS_QUERY_LIMITED_INFORMATION);
		HANDLE d = nullptr;
		if (!nt::ok(dupFn()(owner,value,GetCurrentProcess(),&d,want,0,0)) || !d) return false;
		FILETIME c,x,k,u;
		DWORD code = 0;
		bool ok = thread ? GetThreadTimes(d,&c,&x,&k,&u) && GetExitCodeThread(d,&code) : GetProcessTimes(d,&c,&x,&k,&u) && GetExitCodeProcess(d,&code);
		if (!ok) {
			CloseHandle(d);
			return false;
		}
		l.thread = thread;
		l.start = ftOf(c);
		l.exit = ftOf(x);
		l.code = code;
		l.pid = thread ? GetProcessIdOfThread(d) : GetProcessId(d);
		l.tid = thread ? GetThreadId(d) : 0;
		// signaled and an exit time : it ended. Either one alone is not enough
		l.dead = l.exit && l.pid && (!thread || l.tid) && WaitForSingleObject(d,0) == WAIT_OBJECT_0;
		l.peek = d;
		return true;
	}

	// image of a thread's process. The thread keeps its process object, so the pid can't belong to another one meanwhile
	std::wstring ownerPath(uint32_t pid,std::unordered_map<uint32_t,std::wstring>* cache) {
		if (cache) {
			auto it = cache->find(pid);
			if (it != cache->end()) return it->second;
		}
		std::wstring p;
		HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid);
		if (h) {
			p = ntPath(h);
			CloseHandle(h);
		}
		if (cache) (*cache)[pid] = p;
		return p;
	}

	// a process Windows can't run without, FRS does not even read its handles
	bool critical(HANDLE h) {
		static auto q = nt::fn<QIP>("NtQueryInformationProcess");
		ULONG bt = 0;
		return q && nt::ok(q(h,ProcessBreakOnTermination_,&bt,sizeof(bt),nullptr)) && bt;
	}

	// "" when FRS may swap this process's handles. Whatever it can't check refuses
	std::string skipWhy(HANDLE h,bool full,const std::wstring& path) {
		if (path.empty()) return "FRS can't read its path";
		if (winDir().empty() || startsI(path,winDir())) return "part of Windows, restart it to free them";
		static auto q = nt::fn<QIP>("NtQueryInformationProcess");
		if (!q) return "NtQueryInformationProcess is missing";
		unsigned char lv = 0;
		if (!nt::ok(q(h,ProcessProtectionInformation_,&lv,1,nullptr))) return "FRS can't tell whether it is protected";
		if (lv & 7) return "protected process";
		if (!full) return "FRS can't check it, it needs admin or guards itself";
		ULONG bt = 0;
		if (!nt::ok(q(h,ProcessBreakOnTermination_,&bt,sizeof(bt),nullptr))) return "FRS can't tell whether it is critical";
		if (bt) return "critical system process";
		// PROCESS_MITIGATION_STRICT_HANDLE_CHECK_POLICY, bit 0 RaiseExceptionOnInvalidHandleReference, bit 1 HandleExceptionsPermanentlyEnabled
		static auto gp = (GPMP)(void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"),"GetProcessMitigationPolicy");
		DWORD sh = 0;
		if (!gp || !gp(h,3,&sh,sizeof(sh))) return "FRS can't read its handle checks";
		if (sh & 3) return "it stops on a bad handle (strict handle checks)";
		BOOL dbg = FALSE;
		if (!CheckRemoteDebuggerPresent(h,&dbg)) return "FRS can't tell whether a debugger is attached";
		if (dbg) return "a debugger is attached";
		return "";
	}

	// ended process and thread with one exit code : FRS's own exe started suspended and stopped before it ran a single
	// instruction. Every swapped handle points at one of these, they stay for as long as FRS runs
	struct Keeper {
		HANDLE p = nullptr,t = nullptr;
	};
	std::mutex g_km;
	std::map<uint32_t,Keeper> g_keep;

	bool keeper(uint32_t code,Keeper& out,std::string& err) {
		std::lock_guard<std::mutex> lk(g_km);
		auto it = g_keep.find(code);
		if (it != g_keep.end()) {
			out = it->second;
			return true;
		}
		if (g_keep.size() >= 64) {
			err = "over 64 different exit codes, the rest wait for the next close";
			return false;
		}
		// started from the Win32 path, recognized later through the NT one
		static const std::wstring exe = imagePath(GetCurrentProcess());
		if (exe.empty() || selfPath().empty()) {
			err = "FRS can't read its own path for the placeholder";
			return false;
		}
		std::wstring cmd = L"\"" + exe + L"\" -placeholder";
		STARTUPINFOW si = {};
		si.cb = sizeof(si);
		PROCESS_INFORMATION pi = {};
		if (!CreateProcessW(exe.c_str(),&cmd[0],nullptr,nullptr,FALSE,CREATE_SUSPENDED | CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi)) {
			err = "could not start the placeholder process (error " + std::to_string(GetLastError()) + ")";
			return false;
		}
		DWORD pc = 0,tc = 0;
		bool ok = TerminateProcess(pi.hProcess,code) && WaitForSingleObject(pi.hProcess,5000) == WAIT_OBJECT_0 && WaitForSingleObject(pi.hThread,5000) == WAIT_OBJECT_0 &&
			GetExitCodeProcess(pi.hProcess,&pc) && GetExitCodeThread(pi.hThread,&tc) && pc == code && tc == code;
		if (!ok) {
			TerminateProcess(pi.hProcess,code);
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
			err = "the placeholder process did not end as it should";
			return false;
		}
		out = g_keep[code] = {pi.hProcess,pi.hThread};
		return true;
	}

	// copy src, FRS's handle, into the owner at value. The owner's table hands out the slot it freed last, so a slot it
	// freed meanwhile comes first : take a few, keep the one at value, close the others again. Nothing but FRS knows them
	bool putAt(HANDLE owner,HANDLE src,HANDLE value,ACCESS_MASK acc,ULONG attr,ULONG opts = 0) {
		HANDLE extra[8];
		int n = 0;
		bool ok = false;
		for (int i = 0; i < 8 && !ok; i++) {
			HANDLE v = nullptr;
			if (!nt::ok(dupFn()(GetCurrentProcess(),src,owner,&v,acc,attr,opts)) || !v) break;
			if (v == value) ok = true;
			else extra[n++] = v;
		}
		for (int i = 0; i < n; i++) dupFn()(owner,extra[i],nullptr,nullptr,0,0,DUPLICATE_CLOSE_SOURCE);
		return ok;
	}

	enum { Swapped,Lost,Left };

#ifdef FRS_TEST
	// FRS_TEST_HND race, free or take : makes the rare paths of a swap happen on purpose, on the first slot only
	void testHook(HANDLE owner,HANDLE value,const char* when) {
		static bool done = false;
		const char* e = util::testEnv("FRS_TEST_HND");
		if (!e || done || strcmp(e,when)) return;
		done = true;
		auto put = [owner] {
			HANDLE ev = CreateEventW(nullptr,TRUE,FALSE,nullptr);
			HANDLE v = nullptr;
			dupFn()(GetCurrentProcess(),ev,owner,&v,0,0,DUPLICATE_SAME_ACCESS);
			CloseHandle(ev);
			return v;
		};
		auto drop = [owner](HANDLE v) { dupFn()(owner,v,nullptr,nullptr,0,0,DUPLICATE_CLOSE_SOURCE); };
		if (!strcmp(when,"race")) {
			// the owner closed the dead handle and got a new one in the same slot
			drop(value);
			put();
		} else if (!strcmp(when,"free")) {
			// the owner freed another slot meanwhile, it comes first now
			HANDLE a = put(),b = put();
			drop(a);
			drop(b);
		} else put(); // take : the owner took the slot
	}
#else
	inline void testHook(HANDLE,HANDLE,const char*) {}
#endif

	// take the handle out of the owner, check it is the dead object peek saw, put the placeholder in its slot
	int swapSlot(HANDLE owner,const HEX& e,HANDLE peek,const Keeper& kp,bool thread) {
		static auto cmp = nt::fn<CMP>("NtCompareObjects");
		static auto qo = nt::fn<QO>("NtQueryObject");
		HANDLE ph = thread ? kp.t : kp.p;
		ULONG attr = e.HandleAttributes & OBJ_INHERIT_;
		HANDLE mv = nullptr;
		testHook(owner,e.HandleValue,"race");
		nt::Status st = dupFn()(owner,e.HandleValue,GetCurrentProcess(),&mv,0,0,DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE);
		if (!nt::ok(st) || !mv) {
			// close source can happen even when the copy fails : see what is in the slot now
			HANDLE again = nullptr;
			if (nt::ok(dupFn()(owner,e.HandleValue,GetCurrentProcess(),&again,0,0,DUPLICATE_SAME_ACCESS)) && again) {
				bool same = cmp(peek,again) == nt::SUCCESS;
				CloseHandle(again);
				return same ? Left : Lost;
			}
			return putAt(owner,ph,e.HandleValue,e.GrantedAccess,attr) ? Swapped : Lost;
		}
		Closer mc(mv);
		if (cmp(peek,mv) != nt::SUCCESS) {
			// the slot changed between the check and the move, the owner gets its handle back where it was, same rights
			return putAt(owner,mv,e.HandleValue,0,attr,DUPLICATE_SAME_ACCESS) ? Left : Lost;
		}
		OBI ob = {};
		bool got = nt::ok(qo(mv,0,&ob,sizeof(ob),nullptr));
		testHook(owner,e.HandleValue,"free");
		testHook(owner,e.HandleValue,"take");
		return putAt(owner,ph,e.HandleValue,got ? ob.GrantedAccess : e.GrantedAccess,attr) ? Swapped : Lost;
	}

	struct Owner {
		HANDLE h = nullptr;
		bool full = false,tried = false;
	};

	// a handle table keeps freed slots per processor. On one processor, between taking the dead handle out and putting
	// the placeholder in, the placeholder gets the slot just freed
	struct Pin {
		GROUP_AFFINITY old = {};
		bool on = false;
		int prio;
		Pin() {
			PROCESSOR_NUMBER pn = {};
			GetCurrentProcessorNumberEx(&pn);
			GROUP_AFFINITY ga = {};
			ga.Group = pn.Group;
			ga.Mask = (KAFFINITY)1 << pn.Number;
			on = SetThreadGroupAffinity(GetCurrentThread(),&ga,&old) != 0;
			prio = GetThreadPriority(GetCurrentThread());
			SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_HIGHEST);
		}
		~Pin() {
			if (on) SetThreadGroupAffinity(GetCurrentThread(),&old,nullptr);
			SetThreadPriority(GetCurrentThread(),prio);
		}
		Pin(const Pin&) = delete;
		Pin& operator=(const Pin&) = delete;
	};

}

namespace handles {

	std::string osScan(Scan& s,const std::atomic<bool>* cancel) {
		if (!dupFn()) return "This Windows lacks NtDuplicateObject";
		std::vector<char> buf;
		const HEX* ents = nullptr;
		size_t n = 0;
		USHORT tP = 0,tT = 0;
		std::string err = handleList(buf,ents,n,tP,tT);
		if (!err.empty()) return err;
		s.unix = nowUnix();
		uint32_t self = GetCurrentProcessId();
		std::unordered_map<uint32_t,Owner> owners;
		std::unordered_map<uint32_t,size_t> held; // pid to index in s.holders
		std::map<std::pair<std::pair<bool,uint32_t>,uint64_t>,int> seen; // dead object to index in s.dead
		std::unordered_map<uint32_t,std::wstring> paths;
		std::unordered_set<uint32_t> shut;
		bool stop = false;
		for (size_t i = 0; i < n; i++) {
			if (cancel && *cancel) {
				stop = true;
				break;
			}
			const HEX& e = ents[i];
			if (e.ObjectTypeIndex != tP && e.ObjectTypeIndex != tT) continue;
			uint32_t pid = (uint32_t)(ULONG_PTR)e.UniqueProcessId;
			if (pid == self || pid == 0 || pid == 4) continue;
			Owner& o = owners[pid];
			if (!o.tried) {
				o.tried = true;
				o.h = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_INFORMATION,FALSE,pid);
				o.full = o.h != nullptr;
				if (!o.h) o.h = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid);
				if (o.h && o.full && critical(o.h)) {
					CloseHandle(o.h);
					o.h = nullptr;
				}
			}
			if (!o.h) {
				shut.insert(pid);
				continue;
			}
			bool th = e.ObjectTypeIndex == tT;
			s.checked++;
			Look l;
			if (!look(o.h,e.HandleValue,th,l)) {
				s.unread++;
				continue;
			}
			Closer pc(l.peek);
			if (!l.dead) continue;
			std::wstring img = th ? ownerPath(l.pid,&paths) : ntPath(l.peek);
			if (!img.empty() && sameI(img,selfPath())) {
				s.keepers++;
				continue;
			}
			auto hit = held.find(pid);
			if (hit == held.end()) {
				Holder h;
				h.ref.pid = pid;
				FILETIME c,x,k,u;
				if (GetProcessTimes(o.h,&c,&x,&k,&u)) h.ref.start = ftOf(c);
				std::wstring hp = imagePath(o.h);
				h.ref.name = hp.empty() ? "pid " + std::to_string(pid) : fileOf(hp);
				h.path = text(hp);
				h.skip = skipWhy(o.h,o.full,hp);
				hit = held.emplace(pid,s.holders.size()).first;
				s.holders.push_back(std::move(h));
			}
			Holder& h = s.holders[hit->second];
			if (th && l.pid == pid) {
				h.ownThreads++;
				continue;
			}
			auto key = std::make_pair(std::make_pair(th,th ? l.tid : l.pid),l.start);
			auto dit = seen.find(key);
			if (dit == seen.end()) {
				Dead d;
				d.thread = th;
				d.pid = l.pid;
				d.tid = l.tid;
				d.start = l.start;
				d.exitUnix = unixOf(l.exit);
				d.code = l.code;
				d.name = img.empty() ? "" : fileOf(img);
				dit = seen.emplace(key,(int)s.dead.size()).first;
				s.dead.push_back(std::move(d));
			}
			s.dead[dit->second].refs++;
			h.slots.push_back({(uint64_t)(ULONG_PTR)e.HandleValue,(uint32_t)e.GrantedAccess,dit->second});
		}
		for (auto& o : owners) if (o.second.h) CloseHandle(o.second.h);
		if (stop) return "Cancelled";
		s.shut = (uint32_t)shut.size();
		std::stable_sort(s.holders.begin(),s.holders.end(),[](const Holder& a,const Holder& b) { return a.slots.size() > b.slots.size(); });
		return "";
	}

	Done osClose(const ProcRef& who,const std::vector<Key>& allow,int minutes) {
		Done r;
		static auto cmp = nt::fn<CMP>("NtCompareObjects");
		static auto qo = nt::fn<QO>("NtQueryObject");
		if (!dupFn() || !cmp || !qo) {
			r.err = "needs Windows 10 1607 or later";
			return r;
		}
		if (who.pid == GetCurrentProcessId() || who.pid == 0 || who.pid == 4) {
			r.err = "a system process or FRS itself";
			return r;
		}
		HANDLE h = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_INFORMATION,FALSE,who.pid);
		if (!h) {
			r.err = GetLastError() == ERROR_ACCESS_DENIED ? "access denied, it is protected or needs admin" : "it exited";
			return r;
		}
		Closer hc(h);
		if (!nt::sameStart(h,who.start)) {
			r.err = "it exited, its pid belongs to another process now";
			return r;
		}
		r.err = skipWhy(h,true,imagePath(h));
		if (!r.err.empty()) return r;
		std::vector<char> buf;
		const HEX* ents = nullptr;
		size_t n = 0;
		USHORT tP = 0,tT = 0;
		r.err = handleList(buf,ents,n,tP,tT);
		if (!r.err.empty()) return r;
		uint64_t now = nowUnix();
		Pin pin;
		for (size_t i = 0; i < n; i++) {
			const HEX& e = ents[i];
			if ((uint32_t)(ULONG_PTR)e.UniqueProcessId != who.pid) continue;
			if (e.ObjectTypeIndex != tP && e.ObjectTypeIndex != tT) continue;
			if (e.HandleAttributes & OBJ_PROTECT_CLOSE_) continue;
			bool th = e.ObjectTypeIndex == tT;
			Look l;
			if (!look(h,e.HandleValue,th,l)) continue;
			Closer pc(l.peek);
			if (!l.dead || (th && l.pid == who.pid)) continue;
			Key k{th,th ? l.tid : l.pid,l.start};
			if (std::find(allow.begin(),allow.end(),k) == allow.end()) continue;
			uint64_t ex = unixOf(l.exit);
			if (!ex || now < ex || now - ex < (uint64_t)minutes * 60) continue;
			std::wstring img = th ? ownerPath(l.pid,nullptr) : ntPath(l.peek);
			if (!img.empty() && sameI(img,selfPath())) continue;
			Keeper kp;
			std::string why;
			if (!keeper(l.code,kp,why)) {
				r.failed++;
				r.note = why;
				break;
			}
			int res = swapSlot(h,e,l.peek,kp,th);
			if (res == Swapped) r.swapped++;
			else if (res == Left) r.failed++;
			else {
				// the placeholder missed the slot, leave the rest of this process alone
				r.lost++;
				r.note = "a placeholder missed its slot, FRS stopped there to be safe";
				break;
			}
		}
		return r;
	}

}
#endif // _WIN32
