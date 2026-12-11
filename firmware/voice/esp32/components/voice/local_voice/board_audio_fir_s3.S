// ESP32-S3 PIE signed FIR dot product. Called from the audio task.
// a2 = history within a padded row, a3 = 16-byte-aligned coefficients,
// a4 = number of eight-tap blocks. The caller bounds the sum to int32_t.
    .text
    .align 4
    .global board_audio_fir_accumulate_s3
    .type board_audio_fir_accumulate_s3, @function
board_audio_fir_accumulate_s3:
    entry               a1, 16
    beqz                a4, .Lfir_zero
    movi.n              a5, 0
    wur.accx_0          a5
    wur.accx_1          a5
    ee.ld.128.usar.ip   q0, a2, 16
    // The next history vector becomes the previous one without a register copy.
    srli                a5, a4, 1
    loopnez             a5, .Lfir_tail
    ee.vld.128.ip       q1, a2, 16
    ee.src.q            q2, q0, q1
    ee.vld.128.ip       q3, a3, 16
    ee.vmulas.s16.accx  q2, q3
    ee.vld.128.ip       q0, a2, 16
    ee.src.q            q2, q1, q0
    ee.vld.128.ip       q3, a3, 16
    ee.vmulas.s16.accx  q2, q3
.Lfir_tail:
    bbci                a4, 0, .Lfir_done
    ee.vld.128.ip       q1, a2, 16
    ee.src.q            q2, q0, q1
    ee.vld.128.ip       q3, a3, 16
    ee.vmulas.s16.accx  q2, q3
.Lfir_done:
    rur.accx_0         a2
    retw.n
.Lfir_zero:
    movi.n              a2, 0
    retw.n
    .size board_audio_fir_accumulate_s3, . - board_audio_fir_accumulate_s3
