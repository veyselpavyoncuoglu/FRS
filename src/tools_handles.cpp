#include "handles.h"
#include "domains.h"
#include "mcp.h"
#include <algorithm>
#include <ctime>
#include <map>
#include <stdexcept>

namespace {

	using namespace handles;

	const char* kBusy = "a handle scan or close runs right now, try again in a moment";

	Json textOrNull(const std::string& s) {
		return s.empty() ? Json() : Json(s);
	}

	Json holderJson(const Holder& h,const Scan& s,uint64_t now,int m,bool objs) {
		std::map<int,int> per; // dead index to handles in this holder
		for (auto& x : h.slots) per[x.dead]++;
		int dp = 0,dt = 0,rp = 0;
		uint64_t old = 0;
		for (auto& kv : per) {
			const Dead& d = s.dead[kv.first];
			(d.thread ? dt : dp)++;
			if (now >= d.exitUnix) old = std::max(old,now - d.exitUnix);
		}
		for (auto& x : h.slots) if (ripe(s.dead[x.dead],now,m)) rp++;
		Json j = procs::refJson(h.ref);
		j.set("path",textOrNull(h.path));
		j.set("closable",h.skip.empty()).set("skip_reason",textOrNull(h.skip));
		j.set("dead_processes",dp).set("dead_threads",dt).set("handles",h.slots.size());
		j.set("closable_now",h.skip.empty() ? rp : 0).set("own_thread_handles",h.ownThreads);
		j.set("oldest_ended_seconds_ago",h.slots.empty() ? Json() : Json(old));
		if (objs) {
			Json a = Json::arr();
			int n = 0;
			for (auto& kv : per) {
				if (n++ >= 200) break;
				const Dead& d = s.dead[kv.first];
				Json o = Json::obj();
				o.set("type",d.thread ? "thread" : "process").set("pid",d.pid).set("tid",d.thread ? Json(d.tid) : Json());
				o.set("name",textOrNull(d.name)).set("exit_code",d.code);
				o.set("ended_seconds_ago",now >= d.exitUnix ? Json(now - d.exitUnix) : Json());
				o.set("handles",kv.second).set("old_enough",ripe(d,now,m));
				a.push(std::move(o));
			}
			j.set("objects",std::move(a)).set("objects_truncated",per.size() > 200);
		}
		return j;
	}

	Json deadHandles(const Json& a) {
		bool force = mcp::flagArg(a,"refresh",false);
		bool objs = mcp::flagArg(a,"include_objects",false);
		bool ownOnly = mcp::flagArg(a,"include_own_only",false);
		mcp::numArg(a,"limit",50);
		mcp::numArg(a,"offset",0);
		auto s = latest();
		bool fresh = false;
		if (force || !s || !s->err.empty() || util::nowMs() - s->t > 30000) {
			auto n = scanNow();
			if (n) {
				s = n;
				fresh = true;
			} else if (!s) throw std::runtime_error(kBusy);
		}
		if (!s->err.empty()) throw std::runtime_error(s->err);
		uint64_t now = (uint64_t)std::time(nullptr);
		int m = minAge();
		std::vector<Json> rows;
		int dp = 0,dt = 0,cn = 0,cp = 0;
		uint64_t slots = 0,own = 0;
		for (auto& d : s->dead) (d.thread ? dt : dp)++;
		for (auto& h : s->holders) {
			slots += h.slots.size();
			own += h.ownThreads;
			int r = h.skip.empty() ? ripeSlots(h,*s,m) : 0;
			cn += r;
			if (r) cp++;
			if (!h.slots.empty() || ownOnly) rows.push_back(holderJson(h,*s,now,m,objs));
		}
		Json j = mcp::paged(rows,a,50,500,"holders");
		uint64_t t = util::nowMs();
		j.set("refreshed",fresh).set("scan_age_ms",t >= s->t ? t - s->t : 0).set("min_dead_minutes",m);
		j.set("dead_processes",dp).set("dead_threads",dt).set("handles_to_dead",slots).set("own_thread_handles",own);
		j.set("closable_handles",cn).set("closable_processes",cp);
		j.set("handles_checked",s->checked).set("handles_unreadable",s->unread).set("placeholder_handles",s->keepers);
		j.set("processes_not_readable",s->shut);
		return j;
	}

	Json closeDead(const Json& a) {
		ProcRef r = procs::target(a,true);
		auto s = scanNow();
		if (!s) throw std::runtime_error(kBusy);
		if (!s->err.empty()) throw std::runtime_error(s->err);
		Json j = procs::refJson(r);
		const Holder* h = nullptr;
		for (auto& x : s->holders) if (x.ref == r) h = &x;
		int m = minAge();
		if (!h || h->slots.empty()) {
			j.set("swapped",0).set("note","it holds no handle to another process or thread that ended");
			return j;
		}
		if (!h->skip.empty()) throw std::runtime_error("FRS won't touch this process : " + h->skip);
		if (!ripeSlots(*h,*s,m)) {
			j.set("swapped",0).set("note","none of its dead handles ended at least " + std::to_string(m) + (m == 1 ? " minute" : " minutes") + " ago (setting hndMinAge)");
			return j;
		}
		std::vector<Done> out;
		std::string line;
		if (!closeNow(*s,{r},out,line)) throw std::runtime_error(kBusy);
		appLog("[mcp] " + line);
		const Done& d = out[0];
		if (!d.err.empty()) throw std::runtime_error("refused : " + d.err);
		j.set("swapped",d.swapped).set("closed_without_placeholder",d.lost).set("left",d.failed).set("note",textOrNull(d.note)).set("log_line",line);
		return j;
	}

}

namespace handles {

	void regTools() {
#ifdef _WIN32
		mcp::add("Handles","dead_handles",
			"Processes and threads that ended but stay in kernel memory because some process still holds a handle to them, per holding process. "
			"A leaking program piles these up. Read only : FRS copies each process and thread handle with query rights to look at it and closes the copy. "
			"closable says whether close_dead_handles may touch a process, skip_reason says why not (part of Windows, protected, critical, strict handle checks, debugged). "
			"closable_now counts handles to things that ended at least min_dead_minutes ago (setting hndMinAge). own_thread_handles are handles a process holds to its own ended threads, never closed. "
			"Reuses the last scan for 30 s unless refresh. processes_not_readable may hold more. Windows only.",
			R"j({"type":"object","properties":{
				"refresh":{"type":"boolean","description":"Scan again now"},
				"include_objects":{"type":"boolean","description":"Per holder, the dead processes and threads it holds, at most 200 each"},
				"include_own_only":{"type":"boolean","description":"Also list processes that only hold handles to their own ended threads"},
				"limit":{"type":"integer","description":"Holders per call, default 50, max 500"},
				"offset":{"type":"integer","description":"Holders to skip"}
			}})j",
			mcp::Read,deadHandles);
		mcp::add("Handles","close_dead_handles",
			"In one process from dead_handles, swap its handles to ended processes and threads for handles to an ended FRS placeholder in the same slot. "
			"The program keeps a valid handle that reads as ended with the same exit code, the dead object leaves memory. "
			"Only handles to things that ended at least hndMinAge minutes ago. Never in Windows' own programs, protected, critical, debugged or strict handle check processes, never a process's handles to its own threads. "
			"A program that still means to use such a handle sees another process id and times and could misbehave. Rescans after, log_line says how many dead objects are no longer held. Windows only.",
			R"j({"type":"object","required":["pid","start_time"],"properties":{
				"pid":{"type":"integer","description":"The holding process, from dead_handles"},
				"start_time":{"type":"string","description":"Its start_time from dead_handles, refuses a reused pid"}
			}})j",
			mcp::Danger,closeDead);
#endif
	}

}
