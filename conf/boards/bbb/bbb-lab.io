-- Exclusive stress fixture. Firmware must reserve this OCMC page, PRU0,
-- EDMA3 and WDT1, release PRUSS reset and enable their clocks.
Io.hw_add_devices(function()
  lab = Io.Hw.Device(function()
    compatible = { "turingos,bbb-lab" };
    Resource.reg0 = Io.Res.mmio(0x40308000, 0x40308fff);
    Resource.reg1 = Io.Res.mmio(0x44e35000, 0x44e35fff);
    Resource.reg2 = Io.Res.mmio(0x49000000, 0x49004fff);
    Resource.reg3 = Io.Res.mmio(0x4a300000, 0x4a300fff);
    Resource.reg4 = Io.Res.mmio(0x4a322000, 0x4a322fff);
    Resource.reg5 = Io.Res.mmio(0x4a334000, 0x4a335fff);
  end)
end)
local hw = Io.system_bus()
Io.add_vbusses {
  vbus_lab = Io.Vi.System_bus(function()
    Lab = wrap(hw:match("turingos,bbb-lab"))
  end),
}
