#include "handles.h"
#include "cfg.h"
#include "ui.h"
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <set>

namespace {

	using namespace handles;

	typedef std::pair<uint32_t,uint64_t> PKey;

	std::shared_ptr<task::T> g_job;
	bool g_closing = false,g_asked = false,g_own = false;
	std::set<PKey> g_check;
	PKey g_sel{0,0};
	int g_sortCol = -1;
	bool g_desc = true;
	std::mutex g_lineMu;
	std::string g_line;
	const char* kAsk = "Close dead handles?##hnd";

	enum { CChk,CName,CPid,CProc,CThr,CHnd,CRipe,COwn,COld,CStat,CN };

	struct Row {
		const Holder* h;
		int procs,thr,ripe;
		uint64_t oldest; // seconds since the oldest one ended
		bool can;
	};

	std::string agoS(uint64_t s) {
		if (s < 120) return std::to_string(s) + " s ago";
		if (s < 7200) return std::to_string(s / 60) + " min ago";
		if (s < 172800) return std::to_string(s / 3600) + " h " + std::to_string(s / 60 % 60) + " min ago";
		return std::to_string(s / 86400) + " days ago";
	}

	std::string codeStr(uint32_t c) {
		return c < 0x10000 ? std::to_string(c) : util::hex(c);
	}

	bool running() {
		return (g_job && !g_job->done) || handles::busy();
	}

	void startScan() {
		if (running()) return;
		g_closing = false;
		g_job = task::run([](task::T& t) {
			handles::scanNow(&t.cancel);
			return std::string();
		},false);
	}

	void startClose(std::shared_ptr<const Scan> s,std::vector<ProcRef> who) {
		if (running()) return;
		g_closing = true;
		g_job = task::run([s,who](task::T&) {
			std::vector<Done> out;
			std::string line;
			if (!handles::closeNow(*s,who,out,line)) line = "Close dead handles : failed (a scan or close already runs, try again)";
			std::lock_guard<std::mutex> lk(g_lineMu);
			g_line = line;
			return line;
		},true);
	}

	void statCard(const char* id,const char* label,const std::string& val,const std::string& sub,ImVec4 col,float w,const char* tip) {
		ui::beginCard(id,nullptr,ImVec2(w / ui::px(1.0f),0.0f));
		ImGui::TextDisabled("%s",label);
		ui::tip(tip);
		ui::pushBig();
		ImGui::TextColored(col,"%s",val.c_str());
		ui::popFont();
		ImGui::TextDisabled("%s",sub.c_str());
		ui::endCard();
	}

	std::string statusOf(const Row& r) {
		if (r.can) return "Ready";
		if (!r.h->skip.empty()) return r.h->skip;
		if (r.h->slots.empty()) return "Only its own threads";
		return "Ended too recently";
	}

	bool rowLess(const Row& a,const Row& b,int col,bool desc) {
		auto num = [&](const Row& r) -> int64_t {
			switch (col) {
				case CPid: return r.h->ref.pid;
				case CProc: return r.procs;
				case CThr: return r.thr;
				case CRipe: return r.ripe;
				case COwn: return r.h->ownThreads;
				case COld: return (int64_t)r.oldest;
				case CChk: return r.can;
			}
			return (int64_t)r.h->slots.size();
		};
		if (col == CName || col == CStat) {
			int k = col == CName ? util::lower(a.h->ref.name).compare(util::lower(b.h->ref.name)) : statusOf(a).compare(statusOf(b));
			if (k) return desc ? k > 0 : k < 0;
		} else {
			int64_t x = num(a),y = num(b);
			if (x != y) return desc ? x > y : x < y;
		}
		return a.h->ref.pid < b.h->ref.pid;
	}

	void drawSlots(const Scan& s,const Holder& h) {
		ui::heading((h.ref.name + " (" + std::to_string(h.ref.pid) + ")").c_str());
		if (!h.path.empty()) {
			ImGui::SameLine();
			ImGui::TextDisabled("%s",h.path.c_str());
		}
		if (!h.skip.empty()) ImGui::TextColored(ui::c.warn,"FRS won't touch its handles : %s",h.skip.c_str());
		if (h.ownThreads) ImGui::TextDisabled("%d handles to its own ended threads. FRS never closes those, it may still wait on them.",h.ownThreads);
		if (h.slots.empty()) return;
		if (!ui::beginTable("##hslots",7,ImVec2(0,std::max(80.0f,ImGui::GetContentRegionAvail().y / ui::px(1.0f))),ImGuiTableFlags_SizingFixedFit)) return;
		const char* titles[7] = {"Handle","Type","Ended object","Exit code","Ended","Access","Close"};
		for (int c = 0; c < 7; c++) ImGui::TableSetupColumn(titles[c],(c == 2 ? ImGuiTableColumnFlags_WidthStretch : ImGuiTableColumnFlags_WidthFixed) | ImGuiTableColumnFlags_NoSort);
		ImGui::TableSetupScrollFreeze(0,1);
		ImGui::TableHeadersRow();
		uint64_t now = (uint64_t)std::time(nullptr);
		int m = minAge();
		ImGuiListClipper clip;
		clip.Begin((int)h.slots.size());
		while (clip.Step()) {
			for (int i = clip.DisplayStart; i < clip.DisplayEnd; i++) {
				const Slot& x = h.slots[i];
				const Dead& d = s.dead[x.dead];
				std::string nm = d.name.empty() ? "?" : d.name;
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ui::pushMonoCell();
				ImGui::TextUnformatted(util::hex(x.value).c_str());
				ui::popFont();
				ImGui::TableSetColumnIndex(1);
				ImGui::TextUnformatted(d.thread ? "Thread" : "Process");
				ImGui::TableSetColumnIndex(2);
				std::string t = d.thread ? "thread " + std::to_string(d.tid) + " of " + nm + " (" + std::to_string(d.pid) + ")" : nm + " (" + std::to_string(d.pid) + ")";
				ui::textEllipsis(t.c_str());
				if (d.refs > 1) ui::tip((std::to_string(d.refs) + " handles point at it in the processes FRS could read.").c_str());
				ImGui::TableSetColumnIndex(3);
				ImGui::TextUnformatted(codeStr(d.code).c_str());
				ImGui::TableSetColumnIndex(4);
				ImGui::TextUnformatted(now >= d.exitUnix ? agoS(now - d.exitUnix).c_str() : "?");
				ImGui::TableSetColumnIndex(5);
				ui::pushMonoCell();
				ImGui::TextUnformatted(util::hex(x.access).c_str());
				ui::popFont();
				ImGui::TableSetColumnIndex(6);
				if (!h.skip.empty()) ImGui::TextDisabled("No");
				else if (ripe(d,now,m)) ImGui::TextColored(ui::c.good,"Yes");
				else ImGui::TextDisabled("Too recent");
			}
		}
		ui::endTable();
	}

	void draw() {
		if (!kWin) {
			ImGui::TextWrapped("Windows only. On Linux an ended process stays a zombie until its parent reaps it, no other program can do that for it.");
			return;
		}
		if (!g_asked) {
			g_asked = true;
			startScan();
		}
		auto s = latest();
		bool busy = running();
		int m = minAge();
		uint64_t now = (uint64_t)std::time(nullptr);

		ui::hint("A process or thread that ended stays in kernel memory while any handle to it is open, and programs that forget to close them pile them up. "
			"Close swaps each such handle for one to an ended FRS placeholder in the same slot : the program still holds a valid handle that reads as ended with the same exit code, and the dead object goes away. "
			"Nothing runs on its own. Windows' own programs, protected and critical processes, and handles a program holds to its own threads are never touched.");
		ImGui::Spacing();

		ui::beginCard("##hbar",nullptr);
		ImGui::BeginDisabled(busy);
		if (ui::iconBtn("hscan",ui::IcoRefresh,"Scan again")) startScan();
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted("Ended at least");
		ImGui::SameLine();
		int v = m;
		ImGui::SetNextItemWidth(ui::px(110.0f));
		if (ImGui::InputInt("##hage",&v,5,30)) cfg::seti("hndMinAge",std::max(1,std::min(10080,v)));
		ImGui::SameLine();
		ImGui::TextUnformatted("minutes ago");
		ImGui::SameLine();
		ui::help("Close only touches handles to processes and threads that ended at least this long ago. A program that still means to read one has had that long to do it. Lower is riskier.");
		ImGui::SameLine();
		if (busy) ImGui::TextDisabled(g_closing ? "Closing..." : "Scanning...");
		else if (s && s->err.empty()) {
			ImGui::TextDisabled("Scanned %s, %s process and thread handles checked.",agoS(util::nowMs() > s->t ? (util::nowMs() - s->t) / 1000 : 0).c_str(),util::count(s->checked).c_str());
			if (s->unread || s->keepers) ui::tip((util::count(s->unread) + " could not be checked, FRS has no rights to them. " + util::count(s->keepers) + " already point at an FRS placeholder.").c_str());
		}
		{
			std::lock_guard<std::mutex> lk(g_lineMu);
			if (!g_line.empty()) ImGui::TextColored(g_line.find(": OK") != std::string::npos ? ui::c.good : ui::c.bad,"%s",g_line.c_str());
		}
		ui::endCard();

		if (!s) {
			ui::empty("Scanning handles");
			return;
		}
		if (!s->err.empty()) {
			ImGui::PushStyleColor(ImGuiCol_Text,ui::c.warn);
			ImGui::TextWrapped("%s",s->err.c_str());
			ImGui::PopStyleColor();
			return;
		}

		std::vector<Row> rows;
		int dp = 0,dt = 0,slots = 0,ripeN = 0,ripeP = 0,own = 0,checkN = 0;
		for (auto& d : s->dead) (d.thread ? dt : dp)++;
		for (auto& h : s->holders) {
			Row r{&h,0,0,0,0,false};
			std::set<int> seen;
			for (auto& x : h.slots) {
				const Dead& d = s->dead[x.dead];
				if (seen.insert(x.dead).second) (d.thread ? r.thr : r.procs)++;
				if (ripe(d,now,m)) r.ripe++;
				if (now >= d.exitUnix) r.oldest = std::max(r.oldest,now - d.exitUnix);
			}
			r.can = h.skip.empty() && r.ripe > 0;
			slots += (int)h.slots.size();
			own += h.ownThreads;
			if (r.can) {
				ripeN += r.ripe;
				ripeP++;
				if (g_check.count(PKey(h.ref.pid,h.ref.start))) checkN += r.ripe;
			}
			if (!h.slots.empty() || g_own) rows.push_back(r);
		}

		float sp = ImGui::GetStyle().ItemSpacing.x;
		float w4 = (ImGui::GetContentRegionAvail().x - sp * 3.0f) / 4.0f;
		statCard("##hc1","Dead processes",util::count(dp),"held by " + util::count(slots) + " handles",dp ? ui::c.warn : ui::c.text,w4,"Processes that ended and still sit in kernel memory because a handle to them is open.");
		ImGui::SameLine();
		statCard("##hc2","Dead threads",util::count(dt),own ? "plus " + util::count(own) + " own thread handles" : "held by other processes",dt ? ui::c.warn : ui::c.text,w4,"Threads that ended and are held by another process. A thread keeps its process too, so both go only when both handles do. Handles a program holds to its own ended threads are counted apart and never closed.");
		ImGui::SameLine();
		statCard("##hc3","FRS can close",util::count(ripeN),"in " + util::count(ripeP) + (ripeP == 1 ? " process" : " processes"),ripeN ? ui::c.good : ui::c.text,w4,"Handles in processes FRS may touch, to things that ended at least the time above ago.");
		ImGui::SameLine();
		statCard("##hc4","Not looked into",util::count(s->shut),"protected or system processes",ui::c.text,w4,"Processes that hold process or thread handles but that FRS can't open. They may hold dead ones too.");

		ImGui::BeginDisabled(busy || !checkN);
		ui::pushBtnColor(ui::c.bad);
		if (ImGui::Button(("Close checked (" + util::count(checkN) + (checkN == 1 ? " handle)" : " handles)")).c_str())) ui::askOpen(kAsk);
		ui::popBtnColor();
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled(!ripeP);
		if (ImGui::Button("Check all ready")) for (auto& r : rows) if (r.can) g_check.insert(PKey(r.h->ref.pid,r.h->ref.start));
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled(g_check.empty());
		if (ImGui::Button("Uncheck all")) g_check.clear();
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::Checkbox("Own threads too",&g_own);
		ui::tip("Also list programs that only hold handles to their own ended threads. Many leak a few, FRS never closes those.");

		std::string ask = "FRS swaps " + util::count(checkN) + " handles in the checked processes for handles to an ended FRS placeholder, each in the same slot. "
			"Each one points at a process or thread that ended at least " + std::to_string(m) + (m == 1 ? " minute" : " minutes") + " ago. "
			"The program keeps a valid handle that reads as ended with the same exit code, only the process id and times differ. "
			"A program that still means to use one of them could misbehave : close it yourself instead when you are not sure.\n\nSwap them?";
		if (ui::askDraw(kAsk,ask.c_str(),"Swap",true)) {
			std::vector<ProcRef> who;
			for (auto& r : rows) if (r.can && g_check.count(PKey(r.h->ref.pid,r.h->ref.start))) who.push_back(r.h->ref);
			g_check.clear();
			if (!who.empty()) startClose(s,who);
		}

		if (rows.empty()) {
			ui::empty("Nothing holds a handle to a process or thread that ended.");
			return;
		}

#ifdef FRS_TEST
		// env FRS_TEST_HSEL : a pid whose handles show, so the lower part can be looked at
		static bool tsel = false;
		if (const char* e = util::testEnv("FRS_TEST_HSEL")) for (auto& r : rows) if (!tsel && r.h->ref.pid == (uint32_t)atoi(e)) {
			g_sel = PKey(r.h->ref.pid,r.h->ref.start);
			tsel = true;
		}
#endif
		const Row* sel = nullptr;
		for (auto& r : rows) if (PKey(r.h->ref.pid,r.h->ref.start) == g_sel) sel = &r;
		float avail = ImGui::GetContentRegionAvail().y / ui::px(1.0f);
		float th = sel ? std::max(120.0f,avail * 0.45f) : 0.0f;
		if (!ui::beginTable("##hhold",CN,ImVec2(0,th),ImGuiTableFlags_SizingFixedFit)) return;
		const char* titles[CN] = {"","Process","PID","Dead processes","Dead threads","Handles","Can close","Own threads","Oldest","Status"};
		const char* tips[CN] = {"Tick the ones to close","","","Ended processes it holds","Ended threads of other processes it holds","Handles to those","Handles to things that ended long enough ago, in a process FRS may touch",
			"Handles to its own ended threads, never closed","When the oldest one ended","Ready, or why FRS won't touch it"};
		for (int c = 0; c < CN; c++) {
			ImGuiTableColumnFlags f = c == CStat ? ImGuiTableColumnFlags_WidthStretch : ImGuiTableColumnFlags_WidthFixed;
			if (c == CChk || c == CName) f |= ImGuiTableColumnFlags_NoHide;
			if (c == CChk) f |= ImGuiTableColumnFlags_NoSort | ImGuiTableColumnFlags_NoResize;
			if (c == CHnd) f |= ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_PreferSortDescending;
			float w = c == CChk ? ImGui::GetFrameHeight() : c == CName ? ui::px(170.0f) : c == CStat ? 0.0f : ImGui::CalcTextSize(titles[c]).x + ui::px(24.0f);
			ImGui::TableSetupColumn(titles[c],f,w);
		}
		ImGui::TableSetupScrollFreeze(2,1);
		if (ImGuiTableSortSpecs* sp2 = ImGui::TableGetSortSpecs()) {
			if (sp2->SpecsCount > 0) {
				g_sortCol = sp2->Specs[0].ColumnIndex;
				g_desc = sp2->Specs[0].SortDirection == ImGuiSortDirection_Descending;
			}
			sp2->SpecsDirty = false;
		}
		int col = g_sortCol < 0 ? CHnd : g_sortCol;
		std::stable_sort(rows.begin(),rows.end(),[&](const Row& a,const Row& b) { return rowLess(a,b,col,g_desc); });
		ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
		for (int c = 0; c < CN; c++) {
			if (!ImGui::TableSetColumnIndex(c)) continue;
			ImGui::PushID(c);
			ui::headerCell(titles[c],*tips[c] ? tips[c] : nullptr,c != CChk && c != CName && c != CStat);
			ImGui::PopID();
		}
		for (int i = 0; i < (int)rows.size(); i++) {
			const Row& r = rows[i];
			const Holder& h = *r.h;
			PKey k(h.ref.pid,h.ref.start);
			ImGui::TableNextRow();
			ImGui::PushID(i);
			if (ImGui::TableSetColumnIndex(CChk)) {
				bool on = r.can && g_check.count(k);
				ImGui::BeginDisabled(!r.can || busy);
				ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,ImVec2(ImGui::GetStyle().FramePadding.x,0.0f));
				if (ImGui::Checkbox("##c",&on)) {
					if (on) g_check.insert(k);
					else g_check.erase(k);
				}
				ImGui::PopStyleVar();
				ImGui::EndDisabled();
			}
			if (ImGui::TableSetColumnIndex(CName)) {
				if (ImGui::Selectable(h.ref.name.c_str(),g_sel == k)) g_sel = g_sel == k ? PKey(0,0) : k;
				if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) procwin::open(h.ref);
				if (!h.path.empty()) ui::tip((h.path + "\nClick for its handles, double click opens its window.").c_str());
			}
			if (ImGui::TableSetColumnIndex(CPid)) ui::cellRight(std::to_string(h.ref.pid).c_str());
			if (ImGui::TableSetColumnIndex(CProc)) ui::cellRight(util::count(r.procs).c_str());
			if (ImGui::TableSetColumnIndex(CThr)) ui::cellRight(util::count(r.thr).c_str());
			if (ImGui::TableSetColumnIndex(CHnd)) ui::cellRight(util::count(h.slots.size()).c_str());
			if (ImGui::TableSetColumnIndex(CRipe)) ui::cellRight(util::count(r.ripe).c_str());
			if (ImGui::TableSetColumnIndex(COwn)) ui::cellRight(util::count(h.ownThreads).c_str());
			if (ImGui::TableSetColumnIndex(COld)) ui::cellRight(h.slots.empty() ? "" : agoS(r.oldest).c_str());
			if (ImGui::TableSetColumnIndex(CStat)) {
				std::string st = statusOf(r);
				if (r.can) ImGui::TextColored(ui::c.good,"%s",st.c_str());
				else ui::textEllipsis(st.c_str());
				if (!r.can) ui::tip(st.c_str());
			}
			ImGui::PopID();
		}
		ui::endTable();

		if (sel) {
			ImGui::Spacing();
			drawSlots(*s,*sel->h);
		}
	}

}

namespace handles {

	void initPage() {
		nav::addPage("handles","Handles",ui::IcoHandle,nav::GrpInspect,draw);
		if (kWin) nav::addCmd("Scan dead handles",[] {
			nav::go("handles");
			startScan();
		},"handles zombie leak");
	}

}
