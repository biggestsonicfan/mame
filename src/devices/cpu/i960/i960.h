// license:BSD-3-Clause
// copyright-holders:Farfetch'd, R. Belmont
#ifndef MAME_CPU_I960_I960_H
#define MAME_CPU_I960_I960_H

#pragma once

#include "i960ls.h"


enum
{
	I960_PFP = 0,
	I960_SP  = 1,
	I960_RIP = 2,
	I960_FP  = 31,

	I960_R0 = 0,
	I960_R1 = 1,
	I960_R2 = 2,
	I960_R3 = 3,
	I960_R4 = 4,
	I960_R5 = 5,
	I960_R6 = 6,
	I960_R7 = 7,
	I960_R8 = 8,
	I960_R9 = 9,
	I960_R10 = 10,
	I960_R11 = 11,
	I960_R12 = 12,
	I960_R13 = 13,
	I960_R14 = 14,
	I960_R15 = 15,
	I960_G0 = 16,
	I960_G1 = 17,
	I960_G2 = 18,
	I960_G3 = 19,
	I960_G4 = 20,
	I960_G5 = 21,
	I960_G6 = 22,
	I960_G7 = 23,
	I960_G8 = 24,
	I960_G9 = 25,
	I960_G10 = 26,
	I960_G11 = 27,
	I960_G12 = 28,
	I960_G13 = 29,
	I960_G14 = 30,
	I960_G15 = 31,

	I960_SAT = 32,
	I960_PRCB = 33,
	I960_PC = 34,
	I960_AC = 35,
	I960_IP = 36,
	I960_PIP = 37
};

enum
{
	I960_IRQ0 = 0,
	I960_IRQ1 = 1,
	I960_IRQ2 = 2,
	I960_IRQ3 = 3
};


class i960_cpu_device :  public cpu_device
{
public:
	static constexpr uint16_t BURST = 0x0001;

	void i960_stall()
	{
		m_stalled = true;
		m_IP = m_PIP;
		m_stall_count++;
	}

	// following another MAME's i960 (MAME_I960_LOCKSTEP=follower:..., see i960ls.h)
	bool lockstep_follower() const { return m_ls && m_ls->following(); }

protected:
	i960_cpu_device(const machine_config &mconfig, device_type type, const char *tag, device_t *owner, uint32_t clock);

	enum { I960_RCACHE_SIZE = 4 };

	// device-level overrides
	virtual void device_start() override ATTR_COLD;
	virtual void device_reset() override ATTR_COLD;
	virtual void device_stop() override ATTR_COLD;

	// device_execute_interface overrides
	virtual uint32_t execute_min_cycles() const noexcept override { return 1; } /* ???? TODO: Exact timing unknown */
	virtual uint32_t execute_max_cycles() const noexcept override { return 1; } /* ???? TODO: Exact timing unknown */
	virtual void execute_run() override;
	virtual void execute_set_input(int inputnum, int state) override;

	// device_memory_interface overrides
	virtual space_config_vector memory_space_config() const override;

	// device_state_interface overrides
	virtual void state_string_export(const device_state_entry &entry, std::string &str) const override;

	// device_disasm_interface overrides
	virtual std::unique_ptr<util::disasm_interface> create_disassembler() override;

private:
	void burst_stall_save(uint32_t t1, uint32_t t2, int index, int size, bool iswriteop);

	struct {
		uint32_t t1 = 0, t2 = 0;
		int index = 0, size = 0;
		bool burst_mode = false;
		bool iswriteop = false;
	}m_stall_state;
	bool m_stalled;

	address_space_config m_program_config;

	uint32_t m_r[0x20];
	uint32_t m_rcache[I960_RCACHE_SIZE][0x10];
	uint32_t m_rcache_frame_addr[I960_RCACHE_SIZE];
	// rcache_pos = how deep in the stack we are.  0-(I960_RCACHE_SIZE-1) means in-cache.
	// I960_RCACHE_SIZE or greater means out of cache, must save to memory.
	int32_t m_rcache_pos;

	double m_fp[4];

	uint32_t m_SAT;
	uint32_t m_PRCB;
	uint32_t m_PC;
	uint32_t m_AC;
	uint32_t m_TC;  // trace controls: kept for modtc, nothing traces
	uint32_t m_IP;
	uint32_t m_PIP;
	uint32_t m_ICR;

	int m_immediate_irq;
	int m_immediate_vector;
	int  m_immediate_pri;

	int8_t m_irq_line_state[4];

	memory_access<32, 2, 0, ENDIANNESS_LITTLE>::cache m_cache;
	memory_access<32, 2, 0, ENDIANNESS_LITTLE>::specific m_program;

	int m_icount;

	// lockstep (i960ls.h): every bus access goes through ls_access when it is on
	std::unique_ptr<i960_lockstep> m_ls_owner;
	i960_lockstep *m_ls;
	int m_ls_icount0;
	uint32_t m_stall_count;

	uint32_t ls_access(uint32_t kind, offs_t a, uint32_t d, uint16_t *flags);
	uint32_t ls_bus(uint32_t kind, offs_t a, uint32_t d, uint16_t &f);
	void ls_begin(uint32_t kind, uint32_t arg) { m_ls_icount0 = m_icount; m_ls->begin(kind, arg); }
	void ls_end();
	void ls_capture(i960_ls_state &st) const;
	void ls_restore(const i960_ls_state &st);
	void follow_run();
	void follow_record(const i960_lockstep::record &rec);
	void follow_stop(bool diverged);

	uint32_t bus_r8(offs_t a) { return m_ls ? ls_access(i960_lockstep::R8, a, 0, nullptr) : m_program.read_byte(a); }
	uint32_t bus_r16(offs_t a) { return m_ls ? ls_access(i960_lockstep::R16, a, 0, nullptr) : m_program.read_word(a); }
	uint32_t bus_r32(offs_t a) { return m_ls ? ls_access(i960_lockstep::R32, a, 0, nullptr) : m_program.read_dword(a); }
	uint32_t bus_fetch(offs_t a) { return m_ls ? ls_access(i960_lockstep::FETCH, a, 0, nullptr) : m_cache.read_dword(a); }
	std::pair<uint32_t, uint16_t> bus_r8f(offs_t a)
	{
		if (!m_ls)
			return m_program.read_byte_flags(a);
		uint16_t f;
		uint32_t d = ls_access(i960_lockstep::R8F, a, 0, &f);
		return std::make_pair(d, f);
	}
	std::pair<uint32_t, uint16_t> bus_r32f(offs_t a)
	{
		if (!m_ls)
			return m_program.read_dword_flags(a);
		uint16_t f;
		uint32_t d = ls_access(i960_lockstep::R32F, a, 0, &f);
		return std::make_pair(d, f);
	}
	void bus_w8(offs_t a, uint8_t d) { if (m_ls) ls_access(i960_lockstep::W8, a, d, nullptr); else m_program.write_byte(a, d); }
	void bus_w16(offs_t a, uint16_t d) { if (m_ls) ls_access(i960_lockstep::W16, a, d, nullptr); else m_program.write_word(a, d); }
	void bus_w32(offs_t a, uint32_t d) { if (m_ls) ls_access(i960_lockstep::W32, a, d, nullptr); else m_program.write_dword(a, d); }
	uint16_t bus_w8f(offs_t a, uint8_t d)
	{
		if (!m_ls)
			return m_program.write_byte_flags(a, d);
		uint16_t f;
		ls_access(i960_lockstep::W8F, a, d, &f);
		return f;
	}
	uint16_t bus_w32f(offs_t a, uint32_t d)
	{
		if (!m_ls)
			return m_program.write_dword_flags(a, d);
		uint16_t f;
		ls_access(i960_lockstep::W32F, a, d, &f);
		return f;
	}

	uint32_t i960_read_dword_unaligned(uint32_t address);
	std::pair<uint32_t, uint16_t> i960_read_dword_unaligned_flags(uint32_t address);
	uint16_t i960_read_word_unaligned(uint32_t address);
	void i960_write_dword_unaligned(uint32_t address, uint32_t data);
	uint16_t i960_write_dword_unaligned_flags(uint32_t address, uint32_t data);
	void i960_write_word_unaligned(uint32_t address, uint16_t data);
	void send_iac(uint32_t adr);
	uint32_t get_ea(uint32_t opcode);
	uint32_t get_1_ri(uint32_t opcode);
	uint32_t get_2_ri(uint32_t opcode);
	uint64_t get_2_ri64(uint32_t opcode);
	void set_ri(uint32_t opcode, uint32_t val);
	void set_ri2(uint32_t opcode, uint32_t val, uint32_t val2);
	void set_ri64(uint32_t opcode, uint64_t val);
	double get_1_rif(uint32_t opcode);
	double get_2_rif(uint32_t opcode);
	void set_rif(uint32_t opcode, double val);
	double get_1_rifl(uint32_t opcode);
	double get_2_rifl(uint32_t opcode);
	void set_rifl(uint32_t opcode, double val);
	uint32_t get_1_ci(uint32_t opcode);
	uint32_t get_2_ci(uint32_t opcode);
	uint32_t get_disp(uint32_t opcode);
	uint32_t get_disp_s(uint32_t opcode);
	void cmp_s(int32_t v1, int32_t v2);
	void cmp_u(uint32_t v1, uint32_t v2);
	void concmp_s(int32_t v1, int32_t v2);
	void concmp_u(uint32_t v1, uint32_t v2);
	void cmp_d(double v1, double v2);
	void bxx(uint32_t opcode, int mask);
	void bxx_s(uint32_t opcode, int mask);
	void fxx(uint32_t opcode, int mask);
	void test(uint32_t opcode, int mask);
	double round_to_int(double val);
	void execute_op(uint32_t opcode);
	void execute_one();
	void reset_core();
	void set_input_core(int irqline, int state);
	void execute_burst_stall_op(uint32_t opcode);
	void take_interrupt(int vector, int lvl);
	void check_immediate_irqs();
	void check_pending_irqs();
	void do_call(uint32_t adr, int type, uint32_t stack);
	void do_ret_0();
	void do_ret();
};

class i80960ka_device : public i960_cpu_device
{
public:
	// construction/destruction
	i80960ka_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock);
};

class i80960kb_device : public i960_cpu_device
{
public:
	// construction/destruction
	i80960kb_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock);
};

DECLARE_DEVICE_TYPE(I80960KA, i80960ka_device)
DECLARE_DEVICE_TYPE(I80960KB, i80960kb_device)

#endif // MAME_CPU_I960_I960_H
