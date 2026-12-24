# SPDX-License-Identifier: MPL-2.0 OR GPL-2.0+
"""netdev's rings (bcmgenet-rx.c and bcmgenet-tx.c under vamos, over a fake register block): each descriptor
gets the address GENET uses for the buffer, the 68k's plus the DMA offset. SANA-II's writes: test_sana2_tx.py."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.logic

PROGRAM = "LogicRings"
RING = 256
OFFSETS = ["0", "0x40000000", "0xc0000000"]     # none; one; one that wraps to a lower address


@pytest.fixture
def steps(logic_program):
    """The rings after each of the steps given, as LogicRings prints them."""
    program = logic_program(PROGRAM)

    def run(*given: str) -> list[dict[str, str]]:
        found = program.run(*given).steps()
        assert len(found) == len(given)
        assert all(step["forbids"] == "0" for step in found), "Forbid/Permit left unbalanced"
        return found

    return run


@pytest.mark.parametrize("offset", OFFSETS)
def test_every_receive_descriptor_leads_to_its_slot_s_buffer(steps, offset):
    """As the ring is set up, and after a pass that swapped 40 buffers."""
    started, received = steps(f"start={offset}", "receive=40")
    assert started["armed"] == received["armed"] == str(RING)
    assert (received["received"], received["held"], received["buffers_ok"]) == ("40", "40", "yes")


@pytest.mark.parametrize("offset", OFFSETS)
def test_a_packet_s_descriptors_lead_to_its_status_block_and_segments(steps, offset):
    _, one, three = steps(f"start={offset}", "send=1", "send=3")
    assert [step["accepted"] for step in (one, three)] == ["1", "1"]
    assert [step["descriptors"] for step in (one, three)] == ["2", "4"]
    assert all(step["status_ok"] == step["segments_ok"] == "yes" for step in (one, three))
