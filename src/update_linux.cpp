#ifndef _WIN32
#include <cstdio>
#include <string>
#include <vector>
#include <sys/wait.h>
#include "update.h"
#include "util.h"

// Linux builds FRS from source : it only tells about a new release, through curl
namespace upd {

	namespace os {

		bool get(const std::string& url,std::string& body,std::string& err) {
			body.clear();
			if (url.find_first_of("'\\") != std::string::npos) {
				err = "bad address";
				return false;
			}
			std::string cmd = std::string("curl -fsSL ") + (util::testEnv("FRS_TEST_UPDAPI") ? "" : "--proto =https ") +
				"--max-time 30 -H 'User-Agent: FRS/" FRS_VER "' -H 'Accept: application/vnd.github+json' '" + url + "' 2>/dev/null";
			FILE* p = popen(cmd.c_str(),"r");
			if (!p) {
				err = "can't run curl";
				return false;
			}
			char b[65536];
			size_t n;
			bool big = false;
			while ((n = fread(b,1,sizeof(b),p)) > 0) {
				if (body.size() + n > (4u << 20)) big = true;
				else body.append(b,n);
			}
			int st = pclose(p);
			int c = st != -1 && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
			if (c == 0 && !big) return true;
			err = big ? "GitHub's answer is too big" : c == 127 ? "curl is not installed" : c == 22 ? "GitHub refused, too many requests or no release" : c == 6 || c == 7 ? "no internet, or GitHub can't be found"
				: c == 28 ? "timed out" : "curl failed (" + std::to_string(c) + ")";
			return false;
		}

		bool canInstall() { return false; }
		std::string install(const std::string&,uint64_t,const std::string&,task::T&) { return "Linux builds FRS from source"; }
		void quit() {}
		void flash() {}
		void cleanup() {}
		void waitOld(const std::vector<std::string>&) {}
		bool updated() { return false; }

	}

}
#endif
