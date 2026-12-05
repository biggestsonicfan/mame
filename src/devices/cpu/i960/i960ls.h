// license:BSD-3-Clause
// copyright-holders:Rob Krum
/***************************************************************************

    i960ls.h

    Instruction lockstep between two MAME processes' i960 cores.

    The leader (a full machine, e.g. Model 2) records every bus access its
    i960 makes, and the registers after each instruction, into a ring in a
    shared-memory file.  The follower (any machine with an i960, usually the
    bare "i960ls" one) has no bus of its own: its i960 takes every read from
    the ring, checks every write against it, and compares its registers with
    the leader's after each instruction.  The first difference stops it.

    Set it up with an environment variable, one per process:

        MAME_I960_LOCKSTEP=leader:/dev/shm/i960ls        (full MAME)
        MAME_I960_LOCKSTEP=follower:/dev/shm/i960ls      (second MAME)

    Options go between the role and the path, comma separated:
        strict   leader waits for each instruction to be checked, so a
                 debugger on it stops right after the one that differed
        break    break into the debugger (when -debug) on a difference

    The follower may attach at any time: the leader sends its whole state
    first, then the instructions from there on.

***************************************************************************/
#ifndef MAME_CPU_I960_I960LS_H
#define MAME_CPU_I960_I960LS_H

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>


// the i960's state as the lockstep sees it: all uint32_t, core part first
struct i960_ls_state
{
	// core: compared after every instruction
	uint32_t r[32];
	uint32_t ip, pip, pc, ac, tc, sat, prcb, icr;
	uint32_t fp[8];             // four doubles, raw bits
	uint32_t rcache_pos, stalled, burst_mode;
	uint32_t imm_irq, imm_vector, imm_pri;

	// full: the rest, sent on attach and every so often
	uint32_t rcache[4][16];
	uint32_t rcache_frame_addr[4];
	uint32_t irq_line_state[4];
	uint32_t st_t1, st_t2, st_index, st_size, st_iswrite;

	static constexpr int CORE_WORDS = 32 + 8 + 8 + 6;
	static constexpr int FULL_WORDS = CORE_WORDS + 64 + 4 + 4 + 5;

	uint32_t *words() { return reinterpret_cast<uint32_t *>(this); }
	const uint32_t *words() const { return reinterpret_cast<const uint32_t *>(this); }
	static std::string field_name(int word);
};


class i960_lockstep
{
public:
	// bus access kinds (the low bits of an access's op word)
	enum : uint32_t { R8, R16, R32, R8F, R32F, FETCH, W8, W16, W32, W8F, W32F, KIND_MASK = 0xf, STALL = 0x10 };

	// record kinds
	enum : uint32_t { REC_SYNC = 1, REC_RESET, REC_SETIN, REC_IRQCHK, REC_STEP };

	struct record
	{
		uint32_t kind;
		uint32_t arg;
		uint32_t cycles;
		uint32_t index;
	};

	using capture_func = std::function<void (i960_ls_state &)>;

	// nullptr when MAME_I960_LOCKSTEP is unset or another i960 has it
	static std::unique_ptr<i960_lockstep> from_env(device_t &cpu, capture_func capture);
	~i960_lockstep();

	bool following() const { return m_follower; }

	// leader
	void begin(uint32_t kind, uint32_t arg);
	void record_access(uint32_t kind, uint32_t addr, uint32_t data, uint16_t flags, bool stalled);
	bool recording() const { return m_recording; }
	void end(uint32_t cycles, const i960_ls_state &st);

	// follower
	const record *next();           // nullptr: nothing yet, or ended()
	bool ended() const { return m_ended; }
	const i960_ls_state &expected() const { return m_expect; }
	bool replay(uint32_t kind, uint32_t addr, uint32_t &data, uint16_t &flags);
	bool verify(uint32_t cycles, const i960_ls_state &st);
	void finish(bool diverged);
	bool break_on_diff() const { return m_break; }

	struct shm_header;

private:
	i960_lockstep(device_t &cpu, capture_func capture);
	bool parse(const char *spec);
	bool map(bool create);
	bool open_map(bool create);
	void unmap();

	// leader
	void leader_poll();
	void deactivate(const char *why);
	bool wait_space(uint32_t words);
	void publish();
	void push_state(const i960_ls_state &st, bool full);

	// follower
	bool attach();
	uint32_t ring(uint64_t seq) const;
	bool wait_data();
	void decode_state(uint64_t &seq, bool full);
	void diverge(std::string &&why);

	device_t &m_cpu;
	capture_func m_capture;
	bool m_follower = false;
	bool m_strict = false;
	bool m_break = false;
	std::string m_path;

	void *m_map = nullptr;
	size_t m_map_size = 0;
#if defined(_WIN32)
	void *m_file = nullptr;
	void *m_mapping = nullptr;
#endif
	shm_header *m_hdr = nullptr;
	uint32_t *m_ring = nullptr;
	uint32_t m_ring_mask = 0;

	// leader
	bool m_active = false;
	bool m_recording = false;
	uint32_t m_rec_kind = 0;
	std::vector<uint32_t> m_rec;     // record being built
	uint32_t m_naccess = 0;
	i960_ls_state m_prev;            // what the follower knows
	uint64_t m_steps_since_full = 0;
	uint64_t m_sent = 0;

	// follower
	bool m_attached = false;
	bool m_ended = false;
	bool m_diverged = false;
	record m_cur;
	std::vector<uint32_t> m_acc;     // current record's accesses, 3 words each
	size_t m_acc_pos = 0;
	i960_ls_state m_expect;
	std::string m_diff;              // first problem in the current record
	uint64_t m_hdr_next = 0;         // where the next record starts
	bool m_full = false;             // the current record has the whole state
	bool m_said_bye = false;
	bool m_leader_lost = false;      // the leader died without ending
	unsigned m_idle = 0;             // waits with nothing to read
	uint64_t m_checked = 0;
};

#endif // MAME_CPU_I960_I960LS_H
