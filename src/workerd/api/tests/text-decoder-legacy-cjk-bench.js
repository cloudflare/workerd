// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Legacy ICU CJK decoding benchmark (run with disable_text_decoder_cjk_decoder
// to compare C++ IcuDecoder reuse with Rust ONE_SHOT_ICU_CACHE).

export default {
  bench(b) {
    const shiftJis = new TextDecoder('shift_jis');
    const sjisShort = new Uint8Array(32);
    for (let i = 0; i < 32; i += 2) {
      sjisShort[i] = 0x82;
      sjisShort[i + 1] = 0xa0;
    }
    b.run('decode legacy icu shift_jis 32', () =>
      b.blackBox(shiftJis.decode(sjisShort))
    );
  },
};
