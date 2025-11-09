// sysmon.cpp
// Simple 'top'-like system monitor using /proc and ncurses.
// Build: g++ -std=c++17 sysmon.cpp -o sysmon -lncurses

#include <ncurses.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <signal.h>

#include <string>
#include <vector>
#include <map>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <chrono>
#include <thread>
#include <iomanip>
#include <iostream>

using namespace std;
using clock_point = chrono::steady_clock::time_point;

struct ProcInfo {
    int pid = 0;
    string name;
    long utime = 0, stime = 0; // jiffies
    long cutime = 0, cstime = 0;
    long total_time = 0; // utime+stime + children's
    long prev_total_time = 0;
    double cpu_percent = 0.0;
    long rss = 0; // pages
    double mem_percent = 0.0;
    string cmdline;
};

struct CpuTimes {
    unsigned long long total = 0;
    unsigned long long idle = 0;
    unsigned long long prev_total = 0;
};

static long PAGE_SIZE = 4096;
static long CLOCK_TICKS = 100; // will be set from sysconf

// read /proc/stat for overall CPU times
CpuTimes read_cpu_times() {
    CpuTimes ct;
    ifstream f("/proc/stat");
    string line;
    if (!f.is_open()) return ct;
    while (getline(f, line)) {
        if (line.rfind("cpu ", 0) == 0) {
            istringstream iss(line);
            string cpu;
            unsigned long long user, nice, system, idle, iowait, irq, softirq, steal, guest, guest_nice;
            user = nice = system = idle = iowait = irq = softirq = steal = guest = guest_nice = 0;
            iss >> cpu >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal >> guest >> guest_nice;
            ct.idle = idle + iowait;
            ct.total = user + nice + system + ct.idle + irq + softirq + steal + guest + guest_nice;
            break;
        }
    }
    return ct;
}

// read total memory in KB
unsigned long read_total_mem_kb() {
    ifstream f("/proc/meminfo");
    string line;
    unsigned long mem = 0;
    while (getline(f, line)) {
        if (line.rfind("MemTotal:", 0) == 0) {
            istringstream iss(line);
            string key;
            iss >> key >> mem;
            return mem; // in KB
        }
    }
    return 0;
}

// parse /proc/<pid>/stat, statm, cmdline
bool read_proc(int pid, ProcInfo &p) {
    string stat_path = "/proc/" + to_string(pid) + "/stat";
    string statm_path = "/proc/" + to_string(pid) + "/statm";
    string cmd_path = "/proc/" + to_string(pid) + "/cmdline";
    ifstream fs(stat_path);
    if (!fs.is_open()) return false;
    string content;
    getline(fs, content);
    fs.close();
    // parse stat (see `man proc`), fields we need:
    // pid (1) comm (2) state (3) ... utime (14) stime (15) cutime (16) cstime (17) ...
    istringstream iss(content);
    string comm;
    char ch;
    iss >> p.pid;
    iss >> comm; // note: comm is in parentheses
    // remove parentheses
    if (comm.size() >= 2 && comm.front() == '(' && comm.back() == ')') {
        p.name = comm.substr(1, comm.size()-2);
    } else p.name = comm;
    string rest;
    // skip until field 14
    // fields: 3 state, 4 ppid, 5 pgrp... up to 13
    for (int i=0;i<11;i++) iss >> rest; // advances to field 14
    long utime=0,stime=0,cutime=0,cstime=0;
    iss >> utime >> stime >> cutime >> cstime;
    p.utime = utime;
    p.stime = stime;
    p.cutime = cutime;
    p.cstime = cstime;
    p.total_time = p.utime + p.stime + p.cutime + p.cstime;

    ifstream fm(statm_path);
    if (fm.is_open()) {
        long size_pages=0, rss_pages=0;
        fm >> size_pages >> rss_pages;
        p.rss = rss_pages;
        fm.close();
    } else p.rss = 0;

    // cmdline (NUL separated)
    ifstream fc(cmd_path, ios::in|ios::binary);
    if (fc.is_open()) {
        string s((istreambuf_iterator<char>(fc)), istreambuf_iterator<char>());
        for (auto &c2: s) if (c2 == '\0') c2 = ' ';
        p.cmdline = s;
        if (p.cmdline.empty()) p.cmdline = p.name;
        fc.close();
    } else {
        p.cmdline = p.name;
    }

    return true;
}

// Read list of numeric PIDs from /proc
vector<int> list_pids() {
    vector<int> pids;
    DIR *d = opendir("/proc");
    if (!d) return pids;
    struct dirent *de;
    while ((de = readdir(d)) != nullptr) {
        if (de->d_type != DT_DIR) continue;
        string s = de->d_name;
        bool all_digit = !s.empty();
        for (char c: s) if (!isdigit(c)) { all_digit = false; break; }
        if (all_digit) pids.push_back(stoi(s));
    }
    closedir(d);
    return pids;
}

enum SortMode { SORT_CPU, SORT_MEM };

// Format helpers
string format_double(double v, int width=6, int prec=1) {
    ostringstream oss;
    oss << fixed << setprecision(prec) << v;
    return oss.str();
}

// UI and main loop
int main() {
    // initialize system constants
    PAGE_SIZE = sysconf(_SC_PAGESIZE);
    CLOCK_TICKS = sysconf(_SC_CLK_TCK);
    if (CLOCK_TICKS <= 0) CLOCK_TICKS = 100;

    // ncurses init
    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE); // non-blocking getch
    curs_set(0);

    int refresh_interval = 2; // seconds
    SortMode sort_mode = SORT_CPU;
    int selected_index = 0;

    map<int, ProcInfo> prev_procs;
    CpuTimes cpu_prev = read_cpu_times();

    unsigned long total_mem_kb = read_total_mem_kb();

    bool running = true;
    auto last_refresh = chrono::steady_clock::now();

    while (running) {
        // handle input
        int ch = getch();
        if (ch != ERR) {
            switch (ch) {
                case 'q': case 'Q':
                    running = false;
                    break;
                case KEY_UP:
                    if (selected_index > 0) selected_index--;
                    break;
                case KEY_DOWN:
                    selected_index++;
                    break;
                case 's': case 'S':
                    sort_mode = (sort_mode == SORT_CPU) ? SORT_MEM : SORT_CPU;
                    break;
                case 'r': case 'R':
                    last_refresh = chrono::steady_clock::now() - chrono::seconds(refresh_interval);
                    break;
                case '+':
                    if (refresh_interval < 10) refresh_interval++;
                    break;
                case '-':
                    if (refresh_interval > 1) refresh_interval--;
                    break;
                case 'k': case 'K':
                {
                    // Kill selected PID
                    // We'll grab the current list and try to kill the selected one
                    // Build processes quickly to locate selection
                    vector<ProcInfo> quick;
                    vector<int> pids = list_pids();
                    for (int pid : pids) {
                        ProcInfo ptemp;
                        if (read_proc(pid, ptemp)) quick.push_back(ptemp);
                    }
                    // apply same sort to pick entry
                    if (sort_mode == SORT_CPU) {
                        // fallback: cpu_unknown => sort by pid
                        sort(quick.begin(), quick.end(), [](const ProcInfo &a, const ProcInfo &b){
                            if (a.cpu_percent != b.cpu_percent) return a.cpu_percent > b.cpu_percent;
                            return a.pid < b.pid;
                        });
                    } else {
                        sort(quick.begin(), quick.end(), [](const ProcInfo &a, const ProcInfo &b){
                            if (a.mem_percent != b.mem_percent) return a.mem_percent > b.mem_percent;
                            return a.pid < b.pid;
                        });
                    }
                    if (selected_index < 0) selected_index = 0;
                    if (selected_index >= (int)quick.size()) selected_index = (int)quick.size() - 1;
                    if (selected_index >= 0 && selected_index < (int)quick.size()) {
                        int pid_to_kill = quick[selected_index].pid;
                        // confirmation
                        echo();
                        nodelay(stdscr, FALSE);
                        mvprintw(LINES-2, 0, "Kill PID %d (%s)? (y/N): ", pid_to_kill, quick[selected_index].name.c_str());
                        int c = getch();
                        if (c == 'y' || c == 'Y') {
                            int res = kill(pid_to_kill, SIGTERM);
                            if (res == 0) {
                                mvprintw(LINES-2, 0, "Sent SIGTERM to %d                           ", pid_to_kill);
                            } else {
                                mvprintw(LINES-2, 0, "Failed to kill %d (permission or gone).     ", pid_to_kill);
                            }
                        } else {
                            mvprintw(LINES-2, 0, "Cancel.                                      ");
                        }
                        noecho();
                        nodelay(stdscr, TRUE);
                    }
                    break;
                }
                default:
                    break;
            }
        }

        // Check if it's time to refresh
        auto now = chrono::steady_clock::now();
        if (chrono::duration_cast<chrono::seconds>(now - last_refresh).count() >= refresh_interval) {
            last_refresh = now;

            // read current CPU totals
            CpuTimes cpu_now = read_cpu_times();
            unsigned long long total_delta = 0;
            if (cpu_now.total >= cpu_prev.total) total_delta = cpu_now.total - cpu_prev.total;
            else total_delta = 0;

            // read process list
            vector<int> pids = list_pids();
            map<int, ProcInfo> cur_map;

            for (int pid : pids) {
                ProcInfo p;
                if (!read_proc(pid, p)) continue;
                // set previous total_time if exists
                auto it = prev_procs.find(pid);
                if (it != prev_procs.end()) {
                    p.prev_total_time = it->second.total_time;
                } else {
                    p.prev_total_time = p.total_time; // first time
                }
                cur_map[pid] = p;
            }

            // compute CPU% per process: delta_proc_jiffies / delta_total_jiffies * 100
            // Note: /proc uses jiffies based on CLOCK_TICKS; /proc/stat totals are in USER_HZ as well.
            for (auto &kv : cur_map) {
                ProcInfo &p = kv.second;
                long proc_delta = 0;
                if (p.total_time >= p.prev_total_time) proc_delta = p.total_time - p.prev_total_time;
                else proc_delta = 0;
                double cpu_percent = 0.0;
                if (total_delta > 0) {
                    // convert proc_delta in jiffies to "cpu ticks" same base as total_delta (both in USER_HZ)
                    cpu_percent = (100.0 * (double)proc_delta) / (double) total_delta;
                } else {
                    cpu_percent = 0.0;
                }
                p.cpu_percent = cpu_percent;
                // memory percentage
                if (total_mem_kb > 0) {
                    unsigned long long rss_kb = (unsigned long long)p.rss * (PAGE_SIZE/1024);
                    p.mem_percent = 100.0 * double(rss_kb) / double(total_mem_kb);
                } else p.mem_percent = 0.0;
            }

            // Convert map to vector for sorting & display
            vector<ProcInfo> procs;
            procs.reserve(cur_map.size());
            for (auto &kv : cur_map) procs.push_back(kv.second);

            // sort
            if (sort_mode == SORT_CPU) {
                sort(procs.begin(), procs.end(), [](const ProcInfo &a, const ProcInfo &b){
                    if (a.cpu_percent != b.cpu_percent) return a.cpu_percent > b.cpu_percent;
                    return a.pid < b.pid;
                });
            } else {
                sort(procs.begin(), procs.end(), [](const ProcInfo &a, const ProcInfo &b){
                    if (a.mem_percent != b.mem_percent) return a.mem_percent > b.mem_percent;
                    return a.pid < b.pid;
                });
            }

            // Adjust selected index within range
            if (selected_index < 0) selected_index = 0;
            if (selected_index >= (int)procs.size()) selected_index = (int)procs.size()-1;
            if (selected_index < 0) selected_index = 0;

            // Render UI
            clear();

            // Header: system summary
            mvprintw(0,0,"SysMon - lightweight top-like monitor");
            mvprintw(1,0,"Refresh: %d sec  |  Sort: %s  |  Processes: %zu  |  MemTotal: %lu KB",
                     refresh_interval,
                     (sort_mode==SORT_CPU) ? "CPU%" : "MEM%",
                     procs.size(),
                     total_mem_kb
                     );

            // CPU line: compute total CPU% used (1 - idle/total)
            double cpu_used = 0.0;
            if (cpu_now.total > 0) {
                unsigned long long idle_delta = 0;
                if (cpu_prev.total <= cpu_now.total) {
                    idle_delta = cpu_now.idle - cpu_prev.idle;
                }
                unsigned long long tot = 0;
                if (cpu_now.total >= cpu_prev.total) tot = cpu_now.total - cpu_prev.total;
                else tot = 0;
                if (tot > 0) cpu_used = 100.0 * double(tot - idle_delta) / double(tot);
            }
            mvprintw(2,0,"CPU usage (last %ds): %5.1f%%", refresh_interval, cpu_used);

            // column headers
            mvprintw(4,0,"Idx  PID    CPU%   MEM%    RSS(KB)   Name/Command");
            int row = 5;
            int max_rows = LINES - 7;
            for (size_t i = 0; i < procs.size() && i < (size_t)max_rows; ++i) {
                const ProcInfo &p = procs[i];
                int r = row + i;
                if ((int)i == selected_index) {
                    attron(A_REVERSE);
                }
                // each line: idx pid cpu mem rss name
                unsigned long long rss_kb = (unsigned long long)p.rss * (PAGE_SIZE/1024);
                mvprintw(r, 0, "%3zu  %5d  %6s  %6s  %8llu  %.40s",
                         i,
                         p.pid,
                         format_double(p.cpu_percent,6,1).c_str(),
                         format_double(p.mem_percent,6,1).c_str(),
                         rss_kb,
                         p.cmdline.c_str()
                         );
                if ((int)i == selected_index) {
                    attroff(A_REVERSE);
                }
            }

            // bottom help line
            mvprintw(LINES-3, 0, "Controls: Up/Down select | s toggle sort | k kill | +/- interval | r refresh | q quit");

            refresh();

            // rotate saved prev -> cur for next iteration
            prev_procs.clear();
            for (auto &kv : cur_map) prev_procs[kv.first] = kv.second;
            cpu_prev = cpu_now;
        }

        // sleep a bit to avoid busy loop (but remain responsive to keys)
        this_thread::sleep_for(chrono::milliseconds(100));
    }

    // cleanup
    endwin();
    return 0;
}
