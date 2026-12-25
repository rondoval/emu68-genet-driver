# SPDX-License-Identifier: MPL-2.0 OR GPL-2.0+
"""What the driver takes from the device tree (devtree_parse.c under vamos), on the CM4's tree in today's form and
in the new one, and what it refuses; the RAM it uses for DMA; the PHY's pins (unit.c). The rules are those of
the device tree contract (emu68-driver-stack/docs/devicetree-contract-proposal.md, 5.2 and 5.7)."""
from __future__ import annotations

from pathlib import Path

import pytest

from emu68test.vamos import grouped

pytestmark = pytest.mark.logic

PROGRAM = "LogicTree"
OWN = Path(__file__).resolve().parents[1] / "trees"
BOARDS = ("cm4", "cm4-guest", "pi3", "pi3-guest", "pi5", "pi5-guest")

# Emu68's RAM on the CM4 as dma_mem_init() finds it, in Exec's order: each block of /memory less its MemHeader
LOW = (0x01000020, 0x31A00000)
HIGH = (0x40000020, 0x79800000)
UNTOUCHED = 0xFFFFFFFF      # a GPIO register as LogicTree fills it


@pytest.fixture(scope="session")
def blobs(tree_blobs) -> Path:
    """The boards' trees and the suite's own."""
    return tree_blobs(*BOARDS, *(path.stem for path in OWN.glob("*.dts")), own=OWN)


@pytest.fixture
def parse(logic_program, blobs):
    """What DevTreeParse() finds on a tree, with these blocks of RAM."""
    def run(tree: str, *ram: tuple[int, int]) -> dict[str, str]:
        given = [f"ram={start:#x},{end:#x}" for start, end in ram or (HIGH, LOW)]
        found = logic_program(PROGRAM).run(f"tree=TREES:{tree}.dtb", *given, "parse", volumes={"TREES": blobs}).steps()
        assert all(step["forbids"] == "0" for step in found), "Forbid/Permit left unbalanced"
        return found[-1]
    return run


def blocks(step: dict[str, str]) -> list[tuple[int, int]]:
    """The RAM left for DMA."""
    return [(int(block["start"], 16), int(block["end"], 16)) for block in grouped(step, "ram")]


@pytest.mark.parametrize("tree, registers", [("cm4", 0xF7580000), ("cm4-guest", 0xF4D80000)])
def test_the_cm4_s_genet_is_found_on_either_form_of_the_tree(parse, tree, registers):
    """An old Emu68 marks no pin, and its dma-ranges are the firmware's; the answers are the same."""
    step = parse(tree)
    assert step["found"] == "yes"
    assert (int(step["registers"], 16), int(step["gpio"], 16)) == (registers, 0xF2200000)
    assert (step["irq"], step["phy"], step["mode"]) == ("189", "0", "rgmii-rxid")
    assert (int(step["offset"], 16), blocks(step)) == (0, [HIGH, LOW])


@pytest.mark.parametrize("tree", ["pi3", "pi3-guest", "pi5", "pi5-guest", "other-genet", "reserved"])
def test_a_port_that_is_no_pi_4_genet_or_not_ours_is_refused(parse, tree):
    """A Pi 3's ethernet0 is a USB device and a Pi 5's is in the RP1; another chip's GENET; one Emu68 keeps."""
    assert parse(tree)["found"] == "no"


@pytest.mark.parametrize("tree", ["gpio-reserved", "gpio-other", "short-mac", "no-interrupt", "phy-32", "phy-nowhere"])
def test_a_genet_without_all_the_driver_needs_is_refused(parse, tree):
    """A GPIO controller that is not ours or not a Pi 4's; a station address, an interrupt or a PHY address amiss."""
    assert parse(tree)["found"] == "no"


def test_the_interrupt_the_driver_uses_is_enough(parse):
    """A GENET has a second one, for rings the driver does not use."""
    step = parse("one-interrupt")
    assert (step["found"], step["irq"]) == ("yes", "189")


def test_any_entry_of_compatible_counts(parse):
    assert parse("second-name")["found"] == "yes"


@pytest.mark.parametrize("tree, found", [("first-pin-taken", "no"), ("last-pin-taken", "no"), ("others-taken", "yes")])
def test_a_data_pin_that_is_taken_stops_the_open(parse, tree, found):
    """The management pins do not count: Emu68 keeps them, and sets them up for GENET."""
    assert parse(tree)["found"] == found


@pytest.mark.parametrize("tree, offset, reached", [
    ("moved", 0x40000000, [HIGH, LOW]),
    ("first-block", 0, [LOW]),
    ("second-block", 0, [HIGH]),
    ("past-32-bits", 0x90000000, [LOW]),    # the driver writes 32 bits of an address
])
def test_dma_uses_the_ram_the_tree_says_genet_reaches(parse, tree, offset, reached):
    step = parse(tree)
    assert step["found"] == "yes"
    assert (int(step["offset"], 16), blocks(step)) == (offset, reached)


@pytest.mark.parametrize("tree", ["above-32-bits", "no-reach"])
def test_without_ram_that_genet_reaches_the_open_fails(parse, tree):
    assert parse(tree)["found"] == "no"


def test_a_block_partly_out_of_reach_is_left_out(parse):
    """The pool takes memory from anywhere in a block. In either order: the first block reached gives the window."""
    partly = (0x3F000000, 0x41000000)
    assert blocks(parse("first-block", partly, LOW)) == blocks(parse("first-block", LOW, partly)) == [LOW]


def test_the_station_address_is_the_tree_s(parse):
    assert parse("moved")["mac"] == "02:00:00:00:00:5e"


def field(step: dict[str, str], kind: str, pin: int, per_register: int, bits: int) -> int:
    """A pin's field in the GPIO registers."""
    return int(step[f"{kind}.{pin // per_register}"], 16) >> (pin % per_register * bits) & ((1 << bits) - 1)


def test_the_pin_setup_leaves_emu68_s_function_registers_alone(logic_program):
    """Pins 0 to 29: their functions are Emu68's; of 28 and 29 the pulls are set. Then the data pins, 46 to 57."""
    (step,) = logic_program(PROGRAM).run("pins").steps()
    assert [int(step[f"function.{register}"], 16) for register in range(4)] == [UNTOUCHED] * 4
    assert int(step["pull.0"], 16) == UNTOUCHED
    assert [field(step, "pull", pin, 16, 2) for pin in (27, 28, 29, 30)] == [3, 1, 2, 3]
    assert [field(step, "function", pin, 10, 3) for pin in range(45, 59)] == [7] + [0] * 12 + [7]
    assert [field(step, "pull", pin, 16, 2) for pin in range(45, 59)] == [3, 1, 1] + [2] * 10 + [3]
