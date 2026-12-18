-- PIO only. No IRQ, DMA, pinmux or clock-control capabilities.
Io.hw_add_devices(function()
  mmc = Io.Hw.Device(function()
    compatible = { "turingos,am335x-hsmmc" };
    Resource.reg0 = Io.Res.mmio(0x48060000, 0x48060fff);
  end)
end)
local hw = Io.system_bus()
Io.add_vbusses {
  vbus_mmc = Io.Vi.System_bus(function()
    MMC = wrap(hw:match("turingos,am335x-hsmmc"))
  end),
}
