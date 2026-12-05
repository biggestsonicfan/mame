// license:BSD-3-Clause
// copyright-holders:Rob Krum
/***************************************************************************

    i960 lockstep follower

    An 80960KB on its own: no memory, no devices, no screen.  It follows
    another MAME's i960 instruction by instruction through a shared-memory
    file, taking every read from it and checking every write, register and
    cycle count against it (src/devices/cpu/i960/i960ls.h):

        MAME_I960_LOCKSTEP=leader:/dev/shm/i960ls   mame sfight ...
        MAME_I960_LOCKSTEP=follower:/dev/shm/i960ls mame i960ls -video none

    It ends when the leader does, or at the first difference (and stays in
    the debugger there when run with -debug).

***************************************************************************/

#include "emu.h"

#include "cpu/i960/i960.h"


namespace {

class i960ls_state : public driver_device
{
public:
	i960ls_state(const machine_config &mconfig, device_type type, const char *tag)
		: driver_device(mconfig, type, tag)
		, m_maincpu(*this, "maincpu")
	{ }

	void i960ls(machine_config &config) ATTR_COLD;

protected:
	virtual void machine_start() override ATTR_COLD;

private:
	required_device<i80960kb_device> m_maincpu;

	void mem_map(address_map &map) ATTR_COLD;
};

void i960ls_state::mem_map(address_map &map)
{
	// nothing: the leader's bus answers every access
}

void i960ls_state::machine_start()
{
	if (!m_maincpu->lockstep_follower())
		fatalerror("i960ls only follows another MAME's i960: set MAME_I960_LOCKSTEP=follower:<file> (the leader's file)\n");
}

void i960ls_state::i960ls(machine_config &config)
{
	I80960KB(config, m_maincpu, 25_MHz_XTAL);    // Model 2's clock; the leader's records set the pace
	m_maincpu->set_addrmap(AS_PROGRAM, &i960ls_state::mem_map);
}

ROM_START( i960ls )
ROM_END

} // anonymous namespace


//    YEAR  NAME    PARENT  COMPAT  MACHINE  INPUT  CLASS         INIT        COMPANY      FULLNAME                         FLAGS
COMP( 2026, i960ls, 0,      0,      i960ls,  0,     i960ls_state, empty_init, "<unknown>", "Intel 80960KB lockstep follower", MACHINE_NO_SOUND_HW )
