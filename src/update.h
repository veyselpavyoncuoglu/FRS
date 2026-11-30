#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "util.h"

// bump with every release, the GitHub tag is v + this
#define FRS_VER "2.2"

// Update check against FRS's GitHub releases, the install on Windows, and What's new once after an update
namespace upd {

	void init(); // option and palette commands, before settings load
	void update(); // UI thread, every frame, also while hidden
	void draw(); // the modals, App::drawUI
	void drawSettings(); // inside the Updates card : version, Check now, What's new, skip
	std::string btn(); // header button label while a newer FRS is out and not skipped, else ""
	void open(); // shows the update window
	std::string ver(); // this FRS's version

	// update_win.cpp and update_linux.cpp
	namespace os {

		bool get(const std::string& url,std::string& body,std::string& err); // HTTPS GET, 200 only, body capped at 4 MB
		bool canInstall(); // Linux builds from source : false
		// downloads url into <exe>.new, checks its size and sha256 (lower hex), puts it in place of the exe and starts it.
		// "ok" when the new FRS runs and this one has to quit, else why it stopped. The old exe is back on any failure
		std::string install(const std::string& url,uint64_t size,const std::string& sha,task::T& t);
		void quit(); // closes this FRS like the tray's Exit, UI thread
		void flash(); // taskbar button blinks while the window is not in front, UI thread
		void cleanup(); // deletes <exe>.old and a leftover <exe>.new
		void waitOld(const std::vector<std::string>& args); // WinMain : -updated pid:start waits up to 60 s for the FRS it replaced to exit
		bool updated(); // this one was started by an update

	}

}
