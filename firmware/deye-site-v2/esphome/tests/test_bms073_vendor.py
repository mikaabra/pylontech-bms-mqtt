"""Cross-check the firmware table against the shipped Richpower XML profile."""
from pathlib import Path
import re
import xml.etree.ElementTree as ET

HERE = Path(__file__).resolve().parent
PROFILE = HERE.parents[3] / "BMS073-H17-BL08-16S-en-US.xml"
HEADER = HERE.parent / "includes/pylontech_protocol.h"


def topic(name):
    """Match the gateway's short tokens to the vendor's English labels."""
    name = "_".join(name.lower().split()).replace("-", "_")
    aliases = {
        "need_calibration_zero": "zero_calibration_needed",
        "the_zero_of_the_gyroscope_is_not_calibrated": "gyro_uncalibrated",
        "gyroscope_locked": "gyro_locked",
        "gyroscope_failure_alarm": "gyro_failure_alarm",
    }
    name = aliases.get(name, name)
    name = name.replace("over_voltage", "overvolt").replace("under_voltage", "undervolt")
    name = name.replace("over_temp", "overtemp").replace("under_temp", "undertemp")
    return name.replace("over_charge_current", "charge_current").replace(
        "over_discharge_current", "discharge_current"
    ).replace("protect_locking", "lock")


def test_vendor_table():
    block, = ET.parse(PROFILE).findall(".//teleSignal_block[SignalType='Ext_Bit']")
    assert block.findtext("ByteNumAdjust") == "-1"
    expected = sorted(
        (int(n.findtext("ByteIndex")), int(n.findtext("BitIndex")),
         n.findtext("Type") == "Protect", topic(n.findtext("Name")))
        for n in block.findall("teleSignal") if n.findtext("Type") in ("Warn", "Protect")
    )
    table = HEADER.read_text().split("BMS073_FLAGS[] = {", 1)[1].split("};", 1)[0]
    actual = sorted(
        (int(byte), int(bit), severity == "true", name)
        for byte, bit, severity, name in re.findall(
            r'\{(\d+), (\d+), (true|false), "(\w+)"\}', table
        )
    )
    assert len(expected) == 47 and actual == expected, set(actual) ^ set(expected)


if __name__ == "__main__":
    test_vendor_table()
    print("BMS073 vendor profile matched all 47 Warn/Protect entries")
