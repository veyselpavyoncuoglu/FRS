#include "update.h"
#include "cfg.h"
#include "json.h"
#include "ui.h"
#include "platform.h"
#include "domains.h"
#include "handles.h"
#include "imgui.h"
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <algorithm>

namespace upd {

	namespace {

		const char* kApi = "https://api.github.com/repos/veyselpavyoncuoglu/FRS/releases/latest";
		const char* kDl = "https://github.com/veyselpavyoncuoglu/FRS/releases/download/";
		const char* kUpd = "FRS update##upd";
		const char* kNews = "What's new##updnews";
		const uint64_t kEvery = 6ull * 3600 * 1000,kRetry = 3600ull * 1000;

		// newest first, a release adds its entry on top. Lines starting with "- " are bullets
		struct Note {
			const char* ver;
			const char* text;
		};
		const Note kNotes[] = {
			{"2.2",
				"- Updates : FRS asks GitHub for a newer release at start and every 6 hours and tells you when one is out. Update now downloads it, checks its size and SHA-256, puts it in place of FRS.exe and restarts FRS. Nothing is downloaded before you click\n"
				"- What's new : this window, once after each update. What's new in the palette or in Settings > Updates opens it again\n"
				"- Settings > Updates : turn the check off, check now, skip a version\n"
				"- On Linux FRS tells you when a new version is out, you build it from source as before"},
		};

		struct Rel {
			std::string tag,ver,notes,date,url,sha;
			uint64_t size = 0;
		};

		// UI thread, all of it
		Rel g_rel; // a release newer than this FRS, tag "" while there is none
		std::shared_ptr<Rel> g_got; // what the running check fills
		std::shared_ptr<task::T> g_chk,g_inst;
		bool g_manual = false,g_first = true,g_hadCfg = false;
		bool g_open = false,g_news = false; // open that window at the next chance
		uint64_t g_next = 0; // nowMs of the next automatic check
		uint64_t g_go = 0; // test : nowMs to start the install at
		uint64_t g_statUnix = 0;
		std::string g_stat,g_err,g_newsFrom,g_shown;

		std::vector<int> parts(const std::string& v) {
			std::vector<int> r;
			size_t i = !v.empty() && (v[0] == 'v' || v[0] == 'V') ? 1 : 0;
			while (i < v.size() && isdigit((unsigned char)v[i])) {
				int n = 0;
				for (; i < v.size() && isdigit((unsigned char)v[i]); i++) n = std::min(n * 10 + (v[i] - '0'),1000000);
				r.push_back(n);
				if (i >= v.size() || v[i] != '.') break;
				i++;
			}
			return r;
		}

		// a older than b : 2.1 < 2.1.1 < 2.2 < 2.10
		bool older(const std::string& a,const std::string& b) {
			std::vector<int> x = parts(a),y = parts(b);
			for (size_t i = 0; i < std::max(x.size(),y.size()); i++) {
				int p = i < x.size() ? x[i] : 0,q = i < y.size() ? y[i] : 0;
				if (p != q) return p < q;
			}
			return false;
		}

		std::string cur() {
			const char* t = util::testEnv("FRS_TEST_UPDVER");
			return t && *t ? t : FRS_VER;
		}

		// task thread
		std::string check(Rel& r) {
			const char* t = util::testEnv("FRS_TEST_UPDAPI");
			std::string body,err;
			if (!os::get(t ? t : kApi,body,err)) return err;
			Json j;
			if (!Json::parse(body,j) || j.t != Json::Obj) return "GitHub sent something that is not JSON";
			r.tag = j.str("tag_name","");
			if (parts(r.tag).empty()) return "the latest release has no version tag";
			r.ver = r.tag[0] == 'v' || r.tag[0] == 'V' ? r.tag.substr(1) : r.tag;
			r.notes = j.str("body","");
			r.date = j.str("published_at","").substr(0,10);
			if (const Json* a = j.get("assets")) for (auto& x : a->a) {
				if (util::lower(x.str("name","")) != "frs.exe") continue;
				r.url = x.str("browser_download_url","");
				r.size = (uint64_t)std::max(0.0,x.num("size",0));
				std::string d = util::lower(x.str("digest",""));
				if (d.compare(0,7,"sha256:") == 0) r.sha = d.substr(7);
			}
			return "";
		}

		// why Update now can't take this release, "" when it can
		std::string why(const Rel& r) {
			if (r.url.empty()) return "This release has no FRS.exe.";
			if (!util::testEnv("FRS_TEST_UPDAPI") && r.url.compare(0,strlen(kDl),kDl)) return "Its FRS.exe is not on FRS's GitHub page.";
			if (!r.size || r.size > (64ull << 20)) return "Its FRS.exe has an odd size.";
			if (r.sha.size() != 64 || r.sha.find_first_not_of("0123456789abcdef") != std::string::npos) return "GitHub gave no SHA-256 for its FRS.exe, so FRS can't check it.";
			return "";
		}

		bool busy() { return appCleaning() || handles::busy(); }

		void startCheck(bool manual) {
			g_manual |= manual;
			if (g_chk) return;
			auto r = std::make_shared<Rel>();
			g_got = r;
			g_chk = task::run([r](task::T&) { return check(*r); },false);
		}

		void startInstall() {
			if (g_inst || g_rel.tag.empty() || !os::canInstall() || !why(g_rel).empty() || busy()) return;
			g_err.clear();
			Rel r = g_rel;
			appLog("Update : downloading FRS v" + r.ver);
			g_inst = task::run([r](task::T& t) { return os::install(r.url,r.size,r.sha,t); },false);
		}

		void checked() {
			std::string err = g_chk->res;
			Rel r = *g_got;
			g_chk.reset();
			g_got.reset();
			bool man = g_manual;
			g_manual = false;
			uint64_t now = util::nowMs();
			g_next = now + (err.empty() ? kEvery : kRetry);
			g_statUnix = (uint64_t)time(nullptr);
			if (!err.empty()) {
				g_stat = "failed (" + err + ")";
				if (man) {
					appLog("Update check : failed (" + err + ")");
					ui::toast("Update check : failed (" + err + ")");
				}
				return;
			}
			if (!older(cur(),r.ver)) {
				g_rel = Rel();
				g_stat = "up to date";
				if (man) ui::toast("FRS v" + cur() + " is up to date");
				return;
			}
			bool skip = r.tag == cfg::gets("updSkip","");
			bool fresh = r.tag != g_shown && !skip;
			g_rel = r;
			g_stat = "v" + r.ver + " is out";
			if (man || fresh) g_open = true;
			if (!fresh) return;
			g_shown = r.tag;
			appLog("Update : FRS v" + r.ver + " is out, this is v" + cur());
			surf::notify("FRS v" + r.ver + " is out","Open FRS to see what changed and update.",false);
			os::flash();
			if (const char* go = util::testEnv("FRS_TEST_UPDGO")) g_go = now + (uint64_t)atoi(go) * 1000 + 1;
		}

		void installed() {
			std::string r = g_inst->res;
			g_inst.reset();
			if (r == "ok") {
				appLog("Update : OK, FRS restarts as v" + g_rel.ver);
				os::quit();
			} else if (r == "cancelled") appLog("Update : cancelled");
			else {
				g_err = r;
				g_open = true;
				appLog("Update : failed (" + r + ")");
			}
		}

		// What's new lists the notes newer than g_newsFrom up to this version, only this version's when it is ""
		bool shows(const char* v) {
			std::string c = cur();
			if (older(c,v)) return false;
			return g_newsFrom.empty() ? !older(v,c) : older(g_newsFrom,v);
		}

		// plain text with the few markdown marks release notes use : # headings, - and * bullets, ** and ` dropped
		void notes(const std::string& txt) {
			size_t p = 0;
			while (p < txt.size()) {
				size_t e = txt.find('\n',p);
				if (e == std::string::npos) e = txt.size();
				std::string l = util::safe(txt.substr(p,e - p));
				p = e + 1;
				for (const char* m : {"**","`"}) for (size_t q; (q = l.find(m)) != std::string::npos;) l.erase(q,strlen(m));
				size_t s = l.find_first_not_of(" \t");
				if (s == std::string::npos) {
					ImGui::Spacing();
					continue;
				}
				l.erase(0,s);
				if (l[0] == '#') {
					l.erase(0,l.find_first_not_of("# "));
					ui::pushBold();
					ImGui::TextUnformatted(l.c_str());
					ui::popFont();
				} else if (l.size() > 2 && (l[0] == '-' || l[0] == '*') && l[1] == ' ') {
					ImGui::Bullet();
					ImGui::SameLine();
					ImGui::BeginGroup();
					ImGui::TextUnformatted(l.c_str() + 2);
					ImGui::EndGroup();
				} else ImGui::TextUnformatted(l.c_str());
			}
		}

		void center() {
			ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(),ImGuiCond_Appearing,ImVec2(0.5f,0.5f));
		}

		void drawNews() {
			center();
			if (!ImGui::BeginPopupModal(kNews,nullptr,ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) return;
			g_news = false;
			const float w = ui::px(480.0f);
			std::string c = cur();
			ui::heading(("What's new in FRS v" + c).c_str());
			ImGui::Spacing();
			std::vector<const Note*> v;
			for (auto& n : kNotes) if (shows(n.ver)) v.push_back(&n);
			ImGui::SetNextWindowSizeConstraints(ImVec2(w,0.0f),ImVec2(w,ui::px(360.0f)));
			ImGui::BeginChild("##news",ImVec2(w,0.0f),ImGuiChildFlags_AutoResizeY);
			ImGui::PushTextWrapPos(0.0f);
			for (auto n : v) {
				if (v.size() > 1) {
					if (n != v.front()) ImGui::Spacing();
					ui::pushBold();
					ImGui::Text("v%s",n->ver);
					ui::popFont();
				}
				notes(n->text);
			}
			if (v.empty()) ImGui::TextDisabled("Nothing written down for this version.");
			ImGui::PopTextWrapPos();
			ImGui::EndChild();
			ImGui::Spacing();
			if (ImGui::Button("OK",ImVec2(ui::px(140.0f),0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
				cfg::sets("updSeen",c);
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}

		void drawUpd() {
			center();
			if (!ImGui::BeginPopupModal(kUpd,nullptr,ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) return;
			g_open = false;
			bool run = g_inst && !g_inst->done;
			if (g_rel.tag.empty() && !run) {
				ImGui::CloseCurrentPopup();
				ImGui::EndPopup();
				return;
			}
			const float w = ui::px(480.0f);
			const ImVec2 bw(ui::px(140.0f),0.0f);
			ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w);
			ui::heading(("FRS v" + g_rel.ver + " is out").c_str());
			std::string sub = "This is v" + cur() + (g_rel.date.empty() ? "" : ", v" + g_rel.ver + " came out " + g_rel.date);
			ImGui::TextDisabled("%s",sub.c_str());
			if (!g_rel.notes.empty()) {
				ImGui::Spacing();
				ImGui::SetNextWindowSizeConstraints(ImVec2(w,0.0f),ImVec2(w,ui::px(320.0f)));
				ImGui::BeginChild("##notes",ImVec2(w,0.0f),ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders);
				ImGui::PushTextWrapPos(0.0f);
				notes(g_rel.notes);
				ImGui::PopTextWrapPos();
				ImGui::EndChild();
			}
			ImGui::Spacing();
			bool inst = os::canInstall();
			std::string bad = inst ? why(g_rel) : "";
			bool wait = inst && !run && bad.empty() && busy();
			if (!inst) ImGui::TextDisabled("FRS on Linux is built from source : in the FRS folder run git pull, then ./build.sh.");
			else if (run) {
				float p = std::min(g_inst->prog.load(),1.0f);
				char ov[48];
				if (p < 1.0f) snprintf(ov,sizeof(ov),"Downloading  %.0f%%",p / 0.95f * 100.0f);
				else snprintf(ov,sizeof(ov),"Installing");
				ui::meter(p,ov,ImVec2(480.0f,20.0f),ui::c.accent);
			} else if (!bad.empty()) ImGui::TextColored(ui::c.warn,"%s Get it from the release page on GitHub instead.",bad.c_str());
			else ImGui::TextDisabled("Update now downloads FRS.exe (%s) from GitHub, checks its size and SHA-256, puts it in place of this FRS.exe and restarts FRS. The old file goes at the next start.",util::size(g_rel.size).c_str());
			if (wait) ImGui::TextColored(ui::c.warn,"A clean or a handle swap runs, Update now waits for it.");
			if (!g_err.empty() && !run) ImGui::TextColored(ui::c.bad,"Update : failed (%s)",g_err.c_str());
			ImGui::PopTextWrapPos();
			ImGui::Spacing();
			if (run) {
				if (ImGui::Button("Cancel",bw)) g_inst->cancel = true;
			} else {
				if (inst) {
					bool off = wait || !bad.empty();
					if (off) ImGui::BeginDisabled();
					ui::pushBtnColor(ui::c.good);
					if (ImGui::Button("Update now",bw)) startInstall();
					ui::popBtnColor();
					if (off) ImGui::EndDisabled();
					ImGui::SameLine();
				}
				if (ImGui::Button(inst ? "Later" : "OK",bw) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
				ImGui::SameLine();
				if (ImGui::Button("Skip this version",bw)) {
					cfg::sets("updSkip",g_rel.tag);
					ImGui::CloseCurrentPopup();
				}
				ui::tip("No window and no header button for this version again. A newer one shows up as usual, Settings > Updates can undo it.");
			}
			ImGui::EndPopup();
		}

	}

	void init() {
		g_hadCfg = !plat::readSettings().empty();
#ifdef _WIN32
		cfg::optBool("updCheck","Updates","Check for updates","Asks GitHub for the newest FRS release at start and every 6 hours and tells you when there is one. Nothing is downloaded or changed before you click Update now.",true);
#else
		cfg::optBool("updCheck","Updates","Check for updates","Asks GitHub for the newest FRS release at start and every 6 hours through curl and tells you when there is one.",true);
#endif
		nav::addCmd("Check for updates",[] { startCheck(true); },"update version new release");
		nav::addCmd("What's new",[] {
			g_newsFrom.clear();
			g_news = true;
		},"changelog release notes update");
	}

	void update() {
		uint64_t now = util::nowMs();
		if (g_first) {
			g_first = false;
			os::cleanup();
			std::string seen = cfg::gets("updSeen",""),c = cur();
			// no updSeen : a first start, or an update from v2.1 or older when there were settings
			bool any = false;
			g_newsFrom = seen;
			for (auto& n : kNotes) any |= shows(n.ver);
			if (any && (seen.empty() ? g_hadCfg : older(seen,c))) g_news = true;
			else if (seen != c) cfg::sets("updSeen",c);
			if (os::updated()) appLog("Update : OK, this is FRS v" + c);
			g_next = now + 5000;
		}
		if (g_chk && g_chk->done) checked();
		else if (!g_chk && cfg::getb("updCheck",true) && now >= g_next) startCheck(false);
		if (g_inst && g_inst->done) installed();
		if (g_go && now >= g_go) {
			g_go = 0;
			startInstall();
		}
	}

	void draw() {
		// a prompt that opened on top of it closed it, it comes back after
		if (g_inst && !g_inst->done) g_open = true;
		if (!ImGui::IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
			if (g_news) {
				g_news = false;
				ImGui::OpenPopup(kNews);
			} else if (g_open) {
				g_open = false;
				if (!g_rel.tag.empty()) ImGui::OpenPopup(kUpd);
			}
		}
		drawNews();
		drawUpd();
	}

	void drawSettings() {
		std::string c = cur();
		ImGui::TextDisabled("This is FRS v%s.",c.c_str());
		bool chk = g_chk != nullptr;
		if (chk) ImGui::BeginDisabled();
		if (ImGui::Button(chk ? "Checking...###updc" : "Check now###updc")) startCheck(true);
		if (chk) ImGui::EndDisabled();
		ImGui::SameLine();
		if (ImGui::Button("What's new##updn")) {
			g_newsFrom.clear();
			g_news = true;
		}
		if (!g_rel.tag.empty()) {
			ImGui::SameLine();
			if (ImGui::Button(("Update to v" + g_rel.ver + "...##updu").c_str())) g_open = true;
		}
		if (!g_stat.empty()) ui::hint(("Last check " + util::timeStr(g_statUnix) + " : " + g_stat).c_str());
		std::string sk = cfg::gets("updSkip","");
		if (!sk.empty() && older(c,sk)) {
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("Skipped : %s",sk.c_str());
			ImGui::SameLine();
			if (ImGui::SmallButton("Undo##upds")) cfg::sets("updSkip","");
		}
	}

	std::string btn() {
		if (g_rel.tag.empty() || g_rel.tag == cfg::gets("updSkip","")) return "";
		return "Update to v" + g_rel.ver;
	}

	void open() { g_open = true; }

	std::string ver() { return cur(); }

}
