#include "handles.h"
#include "cfg.h"
#include "domains.h"
#include <algorithm>
#include <ctime>
#include <set>
#include <tuple>

namespace handles {

	namespace {

		Snap<Scan> g_scan;
		std::atomic<bool> g_busy{false};

		struct Busy {
			bool on = false;
			Busy() {
				bool f = false;
				on = g_busy.compare_exchange_strong(f,true);
			}
			~Busy() {
				if (on) g_busy = false;
			}
		};

		std::shared_ptr<const Scan> scan(const std::atomic<bool>* cancel) {
			auto s = std::make_shared<Scan>();
			s->err = osScan(*s,cancel);
			s->t = util::nowMs();
			if (!s->unix) s->unix = (uint64_t)std::time(nullptr);
			g_scan.put(s);
			return s;
		}

		std::string nOf(int n,const char* one,const char* many) {
			return std::to_string(n) + " " + (n == 1 ? one : many);
		}

	}

	Key keyOf(const Dead& d) {
		return {d.thread,d.thread ? d.tid : d.pid,d.start};
	}

	int minAge() {
		return std::max(1,std::min(10080,cfg::geti("hndMinAge",30)));
	}

	bool ripe(const Dead& d,uint64_t now,int m) {
		return d.exitUnix && now >= d.exitUnix && now - d.exitUnix >= (uint64_t)m * 60;
	}

	int ripeSlots(const Holder& h,const Scan& s,int m) {
		uint64_t now = (uint64_t)std::time(nullptr);
		int n = 0;
		for (auto& x : h.slots) if (ripe(s.dead[x.dead],now,m)) n++;
		return n;
	}

	std::shared_ptr<const Scan> latest() {
		return g_scan.get();
	}

	bool busy() {
		return g_busy;
	}

	std::shared_ptr<const Scan> scanNow(const std::atomic<bool>* cancel) {
		Busy b;
		if (!b.on) return nullptr;
		return scan(cancel);
	}

	bool closeNow(const Scan& s,const std::vector<ProcRef>& who,std::vector<Done>& out,std::string& line) {
		Busy b;
		if (!b.on) return false;
		int m = minAge();
		std::set<std::tuple<bool,uint32_t,uint64_t>> mine;
		int sw = 0,lost = 0,failed = 0,refused = 0,touched = 0;
		std::string why;
		for (auto& r : who) {
			std::vector<Key> allow;
			for (auto& h : s.holders) if (h.ref == r) for (auto& x : h.slots) {
				Key k = keyOf(s.dead[x.dead]);
				allow.push_back(k);
				mine.insert(std::make_tuple(k.thread,k.id,k.start));
			}
			Done d;
			if (allow.empty()) d.err = "it holds no handle to anything that ended";
			else d = osClose(r,allow,m);
			std::string who1 = r.name + " (" + std::to_string(r.pid) + ") : ";
			if (!d.err.empty()) {
				refused++;
				if (why.empty()) why = who1 + d.err;
			} else if (why.empty() && !d.note.empty()) why = who1 + d.note;
			if (d.swapped) touched++;
			sw += d.swapped;
			lost += d.lost;
			failed += d.failed;
			out.push_back(d);
		}
		auto after = scan(nullptr);
		std::string sum = nOf(sw,"handle","handles") + " swapped in " + nOf(touched,"process","processes");
		if (after->err.empty()) {
			// what those processes held that no handle FRS can see holds now
			std::set<std::tuple<bool,uint32_t,uint64_t>> still;
			for (auto& d : after->dead) {
				Key k = keyOf(d);
				still.insert(std::make_tuple(k.thread,k.id,k.start));
			}
			int gp = 0,gt = 0;
			for (auto& k : mine) if (!still.count(k)) (std::get<0>(k) ? gt : gp)++;
			sum += ", " + nOf(gp,"dead process","dead processes") + " and " + nOf(gt,"dead thread","dead threads") + " no longer held";
		}
		std::string det;
		if (lost) det += nOf(lost,"handle","handles") + " closed without a placeholder";
		if (failed) det += (det.empty() ? "" : ", ") + nOf(failed,"handle","handles") + " left as they were";
		if (refused) det += (det.empty() ? "" : ", ") + std::to_string(refused) + " of " + nOf((int)who.size(),"process","processes") + " refused";
		if (!why.empty()) det += (det.empty() ? "" : ". ") + why;
		line = "Close dead handles : " + (lost || failed || refused ? "failed (" + det + ")" : std::string("OK")) + ", " + sum;
		return true;
	}

	void init() {
#ifdef _WIN32
		cfg::optInt("hndMinAge","Handles","Ended at least, minutes","Close only touches handles to processes and threads that ended at least this long ago. A program that still means to read one has had that long to do it. Lower is riskier.",30,1,10080);
#endif
		initPage();
	}

}
