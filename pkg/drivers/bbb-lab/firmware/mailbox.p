// PRU0, local DRAM. One outstanding sequence, commit response last.
// Never access external devices, pins or DDR from this test firmware.
.origin 0
.entrypoint START
START:
    MOV r0, 0
    MOV r1, 0
POLL:
    LBBO r2, r0, 0, 4
    QBEQ POLL, r2, r1
    LBBO r3, r0, 4, 4
    ADD r3, r3, 1
    SBBO r3, r0, 8, 4
    MOV r1, r2
    SBBO r1, r0, 12, 4
    QBA POLL
