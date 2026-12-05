// license:BSD-3-Clause
// copyright-holders:Rob Krum
/***************************************************************************

    i960ls.cpp

    Instruction lockstep between two MAME processes' i960 cores: see i960ls.h.

    Shared file: a header page, then a ring of uint32_t records.  The leader
    is the only writer of wseq, the follower of rseq (except when the leader
    (re)starts a session, while the follower waits for "active").

    Record:  w0  kind | full << 7 | accesses << 8
             w1  argument (step: the instruction's address)
             w2  cycles the core counted for it
             w3  record number (low 32 bits)
             3 words per bus access: op (kind, STALL, flags << 16), address, data
             state: full: FULL_WORDS words; else a 64-bit mask of the core
                    words that changed, then those words

***************************************************************************/

#include "emu.h"
#include "i960ls.h"

#include "debug/debugcpu.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

#if defined(__EMSCRIPTEN__)
#define I960LS_NONE 1
#elif defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif


namespace {

constexpr uint32_t MAGIC = 0x534c3639;      // "96LS"
constexpr uint32_t VERSION = 2;
constexpr uint32_t HEADER_BYTES = 4096;
constexpr uint32_t RING_WORDS = 1 << 22;    // 16 MB
constexpr uint64_t FULL_EVERY = 1 << 16;    // records between full states
constexpr int WAIT_TIMEOUT_S = 60;          // leader gives up on a silent follower

bool s_claimed = false;

const char *const KIND_NAMES[] = { "r8", "r16", "r32", "r8f", "r32f", "fetch", "w8", "w16", "w32", "w8f", "w32f" };

const char *kind_name(uint32_t k)
{
	k &= i960_lockstep::KIND_MASK;
	return k < std::size(KIND_NAMES) ? KIND_NAMES[k] : "?";
}

bool is_write(uint32_t k)
{
	return (k & i960_lockstep::KIND_MASK) >= i960_lockstep::W8;
}

uint32_t this_process()
{
#if defined(I960LS_NONE)
	return 0;
#elif defined(_WIN32)
	return GetCurrentProcessId();
#else
	return uint32_t(getpid());
#endif
}

// false only when the process is certainly gone (killed without ending)
bool process_alive(uint32_t pid)
{
#if defined(I960LS_NONE)
	return true;
#elif defined(_WIN32)
	HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
	if (!h)
		return GetLastError() == ERROR_ACCESS_DENIED;
	bool const alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
	CloseHandle(h);
	return alive;
#else
	return kill(pid_t(pid), 0) == 0 || errno == EPERM;
#endif
}

} // anonymous namespace


struct i960_lockstep::shm_header
{
	uint32_t magic, version, ring_words, header_bytes;
	uint32_t leader_pid;
	alignas(64) std::atomic<uint64_t> wseq;
	alignas(64) std::atomic<uint64_t> rseq;
	alignas(64) std::atomic<uint32_t> attach_req;   // follower: 1 = send me everything
	std::atomic<uint32_t> active;                   // leader: 1 = session running
	std::atomic<uint32_t> leader_done;
	std::atomic<uint32_t> diverged;
	char leader[64];
	char msg[1024];
};

static_assert(sizeof(i960_lockstep::shm_header) <= HEADER_BYTES);
static_assert(std::atomic<uint64_t>::is_always_lock_free);


std::string i960_ls_state::field_name(int w)
{
	static const char *const core[] = { "ip", "pip", "pc", "ac", "tc", "sat", "prcb", "icr" };
	static const char *const tail[] = { "rcache_pos", "stalled", "burst_mode", "imm_irq", "imm_vector", "imm_pri" };
	static const char *const stall[] = { "st_t1", "st_t2", "st_index", "st_size", "st_iswrite" };
	if (w < 16)
		return w == 0 ? "pfp" : w == 1 ? "sp" : w == 2 ? "rip" : util::string_format("r%d", w);
	if (w < 32)
		return w == 31 ? "fp(g15)" : util::string_format("g%d", w - 16);
	if ((w -= 32) < 8)
		return core[w];
	if ((w -= 8) < 8)
		return util::string_format("fp%d.%s", w / 2, (w & 1) ? "hi" : "lo");
	if ((w -= 8) < 6)
		return tail[w];
	if ((w -= 6) < 64)
		return util::string_format("rcache[%d][%d]", w / 16, w % 16);
	if ((w -= 64) < 4)
		return util::string_format("rcache_frame_addr[%d]", w);
	if ((w -= 4) < 4)
		return util::string_format("irq_line_state[%d]", w);
	if ((w -= 4) < 5)
		return stall[w];
	return "?";
}


//**************************************************************************
//  SET-UP
//**************************************************************************

i960_lockstep::i960_lockstep(device_t &cpu, capture_func capture)
	: m_cpu(cpu)
	, m_capture(std::move(capture))
{
	static_assert(sizeof(i960_ls_state) == i960_ls_state::FULL_WORDS * 4);
	memset(&m_prev, 0, sizeof(m_prev));
	memset(&m_expect, 0, sizeof(m_expect));
	memset(&m_cur, 0, sizeof(m_cur));
}

std::unique_ptr<i960_lockstep> i960_lockstep::from_env(device_t &cpu, capture_func capture)
{
#if defined(I960LS_NONE)
	return nullptr;
#else
	const char *spec = getenv("MAME_I960_LOCKSTEP");
	if (!spec || !*spec || s_claimed)
		return nullptr;

	std::unique_ptr<i960_lockstep> ls(new i960_lockstep(cpu, std::move(capture)));
	if (!ls->parse(spec))
		fatalerror("MAME_I960_LOCKSTEP=%s: expected leader[,strict][,break]:<file> or follower[,break]:<file>\n", spec);
	if (!ls->m_follower && !ls->map(true))
		fatalerror("i960 lockstep: cannot create %s\n", ls->m_path);
	if (!ls->m_follower)
	{
		strncpy(ls->m_hdr->leader, cpu.machine().system().name, sizeof(ls->m_hdr->leader) - 1);
		osd_printf_info("i960 lockstep: %s leads through %s%s\n", cpu.tag(), ls->m_path, ls->m_strict ? " (strict)" : "");
	}
	else
		osd_printf_info("i960 lockstep: %s follows %s\n", cpu.tag(), ls->m_path);
	s_claimed = true;
	return ls;
#endif
}

bool i960_lockstep::parse(const char *spec)
{
	std::string s(spec);
	size_t colon = s.find(':');
	if (colon == std::string::npos || colon + 1 >= s.size())
		return false;
	m_path = s.substr(colon + 1);

	std::string opts = s.substr(0, colon) + ",";
	bool role = false;
	for (size_t at = 0, comma; (comma = opts.find(',', at)) != std::string::npos; at = comma + 1)
	{
		std::string o = opts.substr(at, comma - at);
		if (o == "leader" || o == "follower")
		{
			m_follower = (o == "follower");
			role = true;
		}
		else if (o == "strict")
			m_strict = true;
		else if (o == "break")
			m_break = true;
		else
			return false;
	}
	return role;
}

i960_lockstep::~i960_lockstep()
{
	if (m_hdr)
	{
		if (m_follower)
		{
			if (m_attached && !m_diverged)
				m_hdr->attach_req.store(0, std::memory_order_release);
			finish(false);
		}
		else
		{
			m_hdr->active.store(0, std::memory_order_release);
			m_hdr->leader_done.store(1, std::memory_order_release);
		}
	}
	unmap();
#if !defined(I960LS_NONE) && !defined(_WIN32)
	if (!m_follower)
		unlink(m_path.c_str());    // a follower still mapped keeps its copy
#endif
	s_claimed = false;
}


//**************************************************************************
//  SHARED FILE
//**************************************************************************

bool i960_lockstep::map(bool create)
{
	m_map_size = HEADER_BYTES + size_t(RING_WORDS) * 4;
	if (!open_map(create))
		return false;

	m_hdr = reinterpret_cast<shm_header *>(m_map);
	m_ring = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(m_map) + HEADER_BYTES);
	m_ring_mask = RING_WORDS - 1;
	auto &magic = *reinterpret_cast<std::atomic<uint32_t> *>(&m_hdr->magic);
	if (create)
	{
		memset(m_map, 0, HEADER_BYTES);
		new (m_hdr) shm_header();
		m_hdr->version = VERSION;
		m_hdr->ring_words = RING_WORDS;
		m_hdr->header_bytes = HEADER_BYTES;
		m_hdr->leader_pid = this_process();
		magic.store(MAGIC, std::memory_order_release);
		return true;
	}
	if (magic.load(std::memory_order_acquire) != MAGIC || m_hdr->version != VERSION || m_hdr->ring_words != RING_WORDS)
	{
		unmap();
		return false;
	}
	return true;
}

#if defined(I960LS_NONE)

bool i960_lockstep::open_map(bool create)
{
	return false;
}

#elif defined(_WIN32)

bool i960_lockstep::open_map(bool create)
{
	HANDLE f = CreateFileA(m_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, create ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (f == INVALID_HANDLE_VALUE)
		return false;
	HANDLE m = CreateFileMappingA(f, nullptr, PAGE_READWRITE, 0, DWORD(m_map_size), nullptr);
	void *p = m ? MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, m_map_size) : nullptr;
	if (!p)
	{
		if (m)
			CloseHandle(m);
		CloseHandle(f);
		return false;
	}
	m_file = f;
	m_mapping = m;
	m_map = p;
	return true;
}

#else

bool i960_lockstep::open_map(bool create)
{
	int fd;
	if (create)
	{
		unlink(m_path.c_str());    // a new file: a follower of the last run keeps the old one
		fd = open(m_path.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
		if (fd >= 0 && ftruncate(fd, m_map_size) != 0)
		{
			close(fd);
			return false;
		}
	}
	else
	{
		fd = open(m_path.c_str(), O_RDWR);
		struct stat st;
		if (fd >= 0 && (fstat(fd, &st) != 0 || size_t(st.st_size) < m_map_size))
		{
			close(fd);
			return false;
		}
	}
	if (fd < 0)
		return false;
	void *p = mmap(nullptr, m_map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED)
		return false;
	m_map = p;
	return true;
}

#endif

void i960_lockstep::unmap()
{
	if (!m_map)
		return;
#if defined(_WIN32)
	UnmapViewOfFile(m_map);
	CloseHandle(HANDLE(m_mapping));
	CloseHandle(HANDLE(m_file));
#elif !defined(I960LS_NONE)
	munmap(m_map, m_map_size);
#endif
	m_map = nullptr;
	m_hdr = nullptr;
	m_ring = nullptr;
}


//**************************************************************************
//  LEADER
//**************************************************************************

void i960_lockstep::leader_poll()
{
	if (m_active)
	{
		if (!m_hdr->attach_req.load(std::memory_order_relaxed) || m_hdr->diverged.load(std::memory_order_relaxed))
			deactivate(nullptr);
		return;
	}
	if (!m_hdr->attach_req.load(std::memory_order_acquire) || m_hdr->diverged.load(std::memory_order_relaxed))
		return;

	// a follower asked: start a session with the whole state
	m_hdr->rseq.store(m_hdr->wseq.load(std::memory_order_relaxed), std::memory_order_relaxed);
	m_active = true;
	m_hdr->active.store(1, std::memory_order_release);
	osd_printf_info("i960 lockstep: follower attached\n");

	i960_ls_state st;
	m_capture(st);
	m_rec.assign({ REC_SYNC | 0x80, 0, 0, uint32_t(m_sent) });
	push_state(st, true);
	publish();
}

void i960_lockstep::deactivate(const char *why)
{
	if (!m_active)
		return;
	m_active = false;
	m_recording = false;
	m_hdr->active.store(0, std::memory_order_release);
	if (m_hdr->diverged.load(std::memory_order_acquire))
	{
		osd_printf_error("i960 lockstep: the follower differs: %s\n", m_hdr->msg);
		if (m_break && (m_cpu.machine().debug_flags & DEBUG_FLAG_ENABLED))
			m_cpu.debug()->halt_on_next_instruction("i960 lockstep: the follower differs\n");
	}
	else
		osd_printf_info("i960 lockstep: follower %s after %u records\n", why ? why : "left", unsigned(m_sent));
}

void i960_lockstep::begin(uint32_t kind, uint32_t arg)
{
	m_recording = false;
	leader_poll();
	if (!m_active)
		return;
	m_rec.assign({ kind, arg, 0, 0 });
	m_naccess = 0;
	m_rec_kind = kind;
	m_recording = true;
}

void i960_lockstep::record_access(uint32_t kind, uint32_t addr, uint32_t data, uint16_t flags, bool stalled)
{
	if (!m_recording)
		return;
	m_rec.push_back(kind | (stalled ? STALL : 0) | (uint32_t(flags) << 16));
	m_rec.push_back(addr);
	m_rec.push_back(data);
	m_naccess++;
}

void i960_lockstep::end(uint32_t cycles, const i960_ls_state &st)
{
	if (!m_recording)
		return;
	m_recording = false;
	if (m_rec_kind == REC_IRQCHK && !m_naccess)
		return;    // no interrupt taken: nothing happened

	bool full = ++m_steps_since_full >= FULL_EVERY;
	m_rec[0] = m_rec_kind | (full ? 0x80 : 0) | (m_naccess << 8);
	m_rec[2] = cycles;
	m_rec[3] = uint32_t(m_sent);
	push_state(st, full);
	publish();
}

void i960_lockstep::push_state(const i960_ls_state &st, bool full)
{
	const uint32_t *w = st.words();
	uint32_t *prev = m_prev.words();
	if (full)
	{
		m_rec.insert(m_rec.end(), w, w + i960_ls_state::FULL_WORDS);
		m_prev = st;
		m_steps_since_full = 0;
		return;
	}
	uint64_t mask = 0;
	for (int i = 0; i < i960_ls_state::CORE_WORDS; i++)
		if (w[i] != prev[i])
			mask |= uint64_t(1) << i;
	m_rec.push_back(uint32_t(mask));
	m_rec.push_back(uint32_t(mask >> 32));
	for (int i = 0; i < i960_ls_state::CORE_WORDS; i++)
		if (BIT(mask, i))
		{
			m_rec.push_back(w[i]);
			prev[i] = w[i];
		}
}

// wait until the follower has read enough to leave room for 'words' more
// (or, strict, everything); false if it left or stopped reading
bool i960_lockstep::wait_space(uint32_t words)
{
	uint64_t const w = m_hdr->wseq.load(std::memory_order_relaxed);
	uint64_t last = m_hdr->rseq.load(std::memory_order_acquire);
	auto since = std::chrono::steady_clock::now();
	for (unsigned spin = 0; ; spin++)
	{
		uint64_t r = m_hdr->rseq.load(std::memory_order_acquire);
		if (words ? (w + words - r <= RING_WORDS) : (r == w))
			return true;
		if (!m_hdr->attach_req.load(std::memory_order_relaxed) || m_hdr->diverged.load(std::memory_order_relaxed))
			return false;
		if (r != last)
		{
			last = r;
			since = std::chrono::steady_clock::now();
		}
		else if ((spin & 1023) == 1023 && std::chrono::steady_clock::now() - since > std::chrono::seconds(WAIT_TIMEOUT_S))
		{
			deactivate("stopped reading");
			return false;
		}
		if (spin < 256)
			std::this_thread::yield();
		else
			std::this_thread::sleep_for(std::chrono::microseconds(20));
	}
}

void i960_lockstep::publish()
{
	uint32_t const n = uint32_t(m_rec.size());
	if (!wait_space(n))
	{
		deactivate(nullptr);
		return;
	}
	uint64_t w = m_hdr->wseq.load(std::memory_order_relaxed);
	for (uint32_t i = 0; i < n; i++)
		m_ring[(w + i) & m_ring_mask] = m_rec[i];
	m_hdr->wseq.store(w + n, std::memory_order_release);
	m_sent++;
	if (m_strict && !wait_space(0))
		deactivate(nullptr);
}


//**************************************************************************
//  FOLLOWER
//**************************************************************************

bool i960_lockstep::attach()
{
	if (!m_hdr)
	{
		if (!map(false))
		{
			static bool said;
			if (!said)
				osd_printf_info("i960 lockstep: waiting for a leader at %s\n", m_path);
			said = true;
			return false;
		}
		m_hdr->diverged.store(0, std::memory_order_relaxed);
		m_hdr->attach_req.store(1, std::memory_order_release);
		osd_printf_info("i960 lockstep: following %s (%s)\n", m_path, m_hdr->leader);
	}
	if (m_hdr->leader_done.load(std::memory_order_acquire))
	{
		osd_printf_info("i960 lockstep: the leader had already ended\n");
		m_ended = true;
		return false;
	}
	if (!m_hdr->active.load(std::memory_order_acquire))
		return false;
	m_attached = true;
	return true;
}

uint32_t i960_lockstep::ring(uint64_t seq) const
{
	return m_ring[seq & m_ring_mask];
}

// a record waiting? false after ~2 ms without one, so the machine keeps going
bool i960_lockstep::wait_data()
{
	uint64_t const r = m_hdr->rseq.load(std::memory_order_relaxed);
	auto start = std::chrono::steady_clock::now();
	for (unsigned spin = 0; ; spin++)
	{
		if (m_hdr->wseq.load(std::memory_order_acquire) > r)
			return true;
		if (!m_hdr->active.load(std::memory_order_acquire) || m_hdr->leader_done.load(std::memory_order_acquire))
		{
			if (m_hdr->wseq.load(std::memory_order_acquire) > r)
				return true;
			m_ended = true;
			return false;
		}
		if ((spin & 255) == 255 && std::chrono::steady_clock::now() - start > std::chrono::milliseconds(2))
		{
			// about once a second of waiting: is the leader still there?
			if (++m_idle % 500 == 0 && !process_alive(m_hdr->leader_pid))
			{
				osd_printf_error("i960 lockstep: the leader (process %u) is gone without ending\n", m_hdr->leader_pid);
				m_ended = m_leader_lost = true;
			}
			return false;
		}
		std::this_thread::yield();
	}
}

void i960_lockstep::decode_state(uint64_t &seq, bool full)
{
	uint32_t *w = m_expect.words();
	if (full)
	{
		for (int i = 0; i < i960_ls_state::FULL_WORDS; i++)
			w[i] = ring(seq++);
		return;
	}
	uint64_t mask = ring(seq) | (uint64_t(ring(seq + 1)) << 32);
	seq += 2;
	for (int i = 0; i < i960_ls_state::CORE_WORDS; i++)
		if (BIT(mask, i))
			w[i] = ring(seq++);
}

const i960_lockstep::record *i960_lockstep::next()
{
	if (m_ended || m_diverged)
		return nullptr;
	if (!m_attached && !attach())
		return nullptr;
	if (!wait_data())
		return nullptr;

	uint64_t seq = m_hdr->rseq.load(std::memory_order_relaxed);
	uint32_t const h = ring(seq);
	m_cur.kind = h & 0x7f;
	m_cur.arg = ring(seq + 1);
	m_cur.cycles = ring(seq + 2);
	m_cur.index = ring(seq + 3);
	seq += 4;
	uint32_t const n = h >> 8;
	m_acc.resize(size_t(n) * 3);
	for (uint32_t i = 0; i < n * 3; i++)
		m_acc[i] = ring(seq++);
	m_acc_pos = 0;
	decode_state(seq, (h & 0x80) != 0);
	m_hdr_next = seq;
	m_full = (h & 0x80) != 0;
	m_diff.clear();
	return &m_cur;
}

// the follower's core makes an access: hand it the leader's, note a difference
bool i960_lockstep::replay(uint32_t kind, uint32_t addr, uint32_t &data, uint16_t &flags)
{
	if (m_acc_pos >= m_acc.size())
	{
		if (m_diff.empty())
			m_diff = util::string_format("extra bus access: %s %08X (data %08X)", kind_name(kind), addr, data);
		flags = 0;
		if (!is_write(kind))
			data = 0;
		return false;
	}
	uint32_t const op = m_acc[m_acc_pos], a = m_acc[m_acc_pos + 1], d = m_acc[m_acc_pos + 2];
	m_acc_pos += 3;
	if (m_diff.empty() && ((op & KIND_MASK) != kind || a != addr || (is_write(kind) && d != data)))
		m_diff = util::string_format("bus access %u: leader %s %08X = %08X, follower %s %08X = %08X",
				unsigned(m_acc_pos / 3 - 1), kind_name(op), a, d, kind_name(kind), addr, is_write(kind) ? data : d);
	if (!is_write(kind))
		data = d;
	flags = uint16_t(op >> 16);
	return (op & STALL) != 0;
}

bool i960_lockstep::verify(uint32_t cycles, const i960_ls_state &st)
{
	if (m_diff.empty() && m_acc_pos < m_acc.size())
	{
		uint32_t const op = m_acc[m_acc_pos];
		m_diff = util::string_format("missing bus access %u of %u: leader %s %08X = %08X",
				unsigned(m_acc_pos / 3), unsigned(m_acc.size() / 3), kind_name(op), m_acc[m_acc_pos + 1], m_acc[m_acc_pos + 2]);
	}
	int const words = m_full ? i960_ls_state::FULL_WORDS : i960_ls_state::CORE_WORDS;
	const uint32_t *mine = st.words(), *theirs = m_expect.words();
	std::string regs;
	for (int i = 0; i < words; i++)
		if (mine[i] != theirs[i])
			regs += util::string_format("\n    %-20s leader %08X  follower %08X", i960_ls_state::field_name(i), theirs[i], mine[i]);
	if (!regs.empty())
		m_diff += (m_diff.empty() ? "registers differ:" : "; registers differ:") + regs;
	if (m_diff.empty() && cycles != m_cur.cycles)
		m_diff = util::string_format("cycles: leader %u, follower %u", m_cur.cycles, cycles);

	if (!m_diff.empty())
	{
		diverge(std::move(m_diff));
		return false;
	}
	m_hdr->rseq.store(m_hdr_next, std::memory_order_release);
	if ((++m_checked & ((uint64_t(1) << 26) - 1)) == 0)
		osd_printf_info("i960 lockstep: %u million records match\n", unsigned(m_checked / 1000000));
	return true;
}

void i960_lockstep::diverge(std::string &&why)
{
	static const char *const recs[] = { "?", "sync", "reset", "set_input", "interrupt", "step" };
	m_diverged = true;
	std::string where = util::string_format("record %u (%s %08X, %u accesses)",
			m_cur.index, m_cur.kind < std::size(recs) ? recs[m_cur.kind] : "?", m_cur.arg, unsigned(m_acc.size() / 3));
	if (m_cur.kind == REC_STEP && !m_acc.empty() && (m_acc[0] & KIND_MASK) == FETCH)
		where += util::string_format(", opcode %08X", m_acc[2]);
	std::string msg = where + ": " + why;
	osd_printf_error("i960 lockstep: DIFFERENT after %u matching records at %s\n", unsigned(m_checked), msg);
	strncpy(m_hdr->msg, msg.c_str(), sizeof(m_hdr->msg) - 1);
	m_hdr->msg[sizeof(m_hdr->msg) - 1] = 0;
	m_hdr->diverged.store(1, std::memory_order_release);
	m_hdr->attach_req.store(0, std::memory_order_release);
}

void i960_lockstep::finish(bool diverged)
{
	if (m_said_bye)
		return;
	m_said_bye = true;
	if (!diverged && !m_diverged)
		osd_printf_info("i960 lockstep: %u records checked, all the same%s\n", unsigned(m_checked),
				m_leader_lost ? " (leader lost)" : m_ended ? " (leader ended)" : "");
}
