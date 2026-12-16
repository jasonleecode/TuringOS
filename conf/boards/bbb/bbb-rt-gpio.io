-- Sole owner of GPIO bank 1 in this lab image.
Io.hw_add_devices(function()
  gpio1 = Io.Hw.Device(function()
    compatible = { "turingos,rt-gpio" };
    Resource.reg0 = Io.Res.mmio(0x4804c000, 0x4804cfff);
    Resource.irq0 = Io.Res.irq(98, Io.Resource.Irq_type_level_high);
  end)
end)
local hw = Io.system_bus()
Io.add_vbusses {
  vbus_rt = Io.Vi.System_bus(function()
    GPIO = wrap(hw:match("turingos,rt-gpio"))
  end),
}
