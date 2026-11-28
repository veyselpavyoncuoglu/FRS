#pragma once
#include "procs.h"
#include "util.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Dead handles : handles that keep a process or thread alive in kernel memory after it ended. Windows only.
// A scan only reads. A close swaps each handle for one to an ended placeholder process in the same slot, so the
// program keeps a valid handle that reads as ended with the same exit code, and the dead object goes away.
namespace handles {

#ifdef _WIN32
	constexpr bool kWin = true;
#else
	constexpr bool kWin = false;
#endif

	// one ended process or thread something still holds
	struct Dead {
		bool thread = false;
		uint32_t pid = 0; // the process, or the thread's process
		uint32_t tid = 0;
		uint64_t start = 0; // creation time, with pid or tid it names one object
		uint64_t exitUnix = 0;
		uint32_t code = 0;
		std::string name; // image name, of the thread's process for a thread. "" unknown
		int refs = 0; // handles to it in the processes FRS could read
	};

	// a handle to a dead object
	struct Slot {
		uint64_t value = 0;
		uint32_t access = 0;
		int dead = -1; // index into Scan::dead
	};

	struct Holder {
		ProcRef ref;
		std::string path;
		std::string skip; // why FRS won't touch its handles, "" when it may
		std::vector<Slot> slots; // its own dead threads are not here
		int ownThreads = 0; // handles to its own ended threads, never closed : it may still wait on them
	};

	struct Scan {
		uint64_t t = 0; // util::nowMs
		uint64_t unix = 0; // wall clock of the scan
		std::string err;
		std::vector<Dead> dead;
		std::vector<Holder> holders; // most handles first
		uint64_t checked = 0; // process and thread handles looked at
		uint64_t unread = 0; // ones FRS could not check
		uint64_t keepers = 0; // ones that already point at an FRS placeholder
		uint32_t shut = 0; // processes holding such handles that FRS can't look into
	};

	// one dead object the user saw, the only ones a close may touch
	struct Key {
		bool thread;
		uint32_t id; // pid or tid
		uint64_t start;
		bool operator==(const Key& o) const { return thread == o.thread && id == o.id && start == o.start; }
	};
	Key keyOf(const Dead& d);

	struct Done {
		int swapped = 0; // the slot now holds a placeholder
		int lost = 0; // closed, but the slot could not get the placeholder
		int failed = 0; // left as it was
		std::string err; // the whole holder was refused
		std::string note; // why some were left or lost
	};

	int minAge(); // minutes, the setting
	bool ripe(const Dead& d,uint64_t nowUnix,int minutes); // ended at least that long ago
	int ripeSlots(const Holder& h,const Scan& s,int minutes); // its handles a close would take now

	std::shared_ptr<const Scan> latest(); // null before the first scan
	bool busy(); // a scan or close runs
	// scan on this thread and publish it. Any thread but the UI one. null when a scan or close already runs
	std::shared_ptr<const Scan> scanNow(const std::atomic<bool>* cancel = nullptr);
	// close the ripe handles of these holders that point at objects in s. Rescans after. Any thread but the UI one.
	// Fills the log line, returns false when another scan or close runs
	bool closeNow(const Scan& s,const std::vector<ProcRef>& who,std::vector<Done>& out,std::string& line);

	void initPage(); // page_handles.cpp

	// OS part, handles_win.cpp and handles_linux.cpp
	std::string osScan(Scan& s,const std::atomic<bool>* cancel);
	Done osClose(const ProcRef& who,const std::vector<Key>& allow,int minutes);

}
