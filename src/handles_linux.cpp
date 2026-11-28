#ifndef _WIN32
#include "handles.h"

namespace handles {

	// a dead Linux process is a zombie until its parent reaps it, nothing outside that parent can do it
	std::string osScan(Scan&,const std::atomic<bool>*) {
		return "Windows only. On Linux an ended process stays a zombie until its parent reaps it, no other program can do that for it.";
	}

	Done osClose(const ProcRef&,const std::vector<Key>&,int) {
		Done d;
		d.err = "Windows only";
		return d;
	}

}
#endif
