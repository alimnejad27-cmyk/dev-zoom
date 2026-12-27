// Any sample rate and channel count to 16 kHz mono (windowed sinc), for the recognizer.
// Taken from src/audio/resample.rs of dictor-fa (https://github.com/Nassami1/dictor-fa), GPL-3.0-or-later.
//
// SPDX-License-Identifier: GPL-3.0-or-later

use std::f32::consts::PI;

pub const TARGET_SAMPLE_RATE: u32 = 16_000;
const FILTER_RADIUS: usize = 12;

pub fn downmix_to_mono(interleaved: &[f32], channels: usize) -> Vec<f32> {
    if channels <= 1 {
        return interleaved.to_vec();
    }
    let frames = interleaved.len() / channels;
    let mut mono = Vec::with_capacity(frames);
    let inv = 1.0 / (channels as f32);
    for frame in interleaved.chunks_exact(channels) {
        let sum: f32 = frame.iter().copied().sum();
        mono.push((sum * inv).clamp(-1.0, 1.0));
    }
    mono
}

pub struct Resampler16k {
    src_rate: u32,
    history: Vec<f32>,
    cursor: f64,
    cutoff: f64,
}

impl Resampler16k {
    pub fn new(src_rate: u32) -> Self {
        let src = src_rate.max(1);
        let ratio = (TARGET_SAMPLE_RATE as f64) / (src as f64);
        Self {
            src_rate: src,
            history: Vec::new(),
            cursor: 0.0,
            cutoff: ratio.min(1.0) * 0.90,
        }
    }

    pub fn push(&mut self, interleaved: &[f32], channels: usize) -> Vec<f32> {
        let mono = downmix_to_mono(interleaved, channels);

        if mono.is_empty() {
            return Vec::new();
        }
        if self.src_rate == TARGET_SAMPLE_RATE {
            return mono;
        }

        const RADIUS: isize = FILTER_RADIUS as isize;
        self.history.extend_from_slice(&mono);

        let step = (self.src_rate as f64) / (TARGET_SAMPLE_RATE as f64);
        let limit = (self.history.len() as f64) - (RADIUS as f64);
        let mut out = Vec::with_capacity(((mono.len() as f64) / step).ceil() as usize + 4);

        while self.cursor < limit {
            let center = self.cursor.floor() as isize;
            let frac = self.cursor - (center as f64);

            let mut acc = 0.0_f64;
            let mut norm = 0.0_f64;
            let a = (RADIUS as f64) * self.cutoff;

            for k in -RADIUS..=RADIUS {
                let idx = (center + k).clamp(0, (self.history.len() - 1) as isize) as usize;
                let x = ((k as f64) - frac) * self.cutoff;
                let w = if x.abs() < 1e-9 {
                    1.0
                } else if x.abs() < a {
                    let pix = (PI as f64) * x;
                    let pix_a = pix / a;
                    (pix.sin() / pix) * (pix_a.sin() / pix_a)
                } else {
                    0.0
                };
                acc += (self.history[idx] as f64) * w;
                norm += w;
            }

            let val = if norm.abs() > 1e-9 {
                (acc / norm) as f32
            } else {
                0.0
            };
            out.push(val.clamp(-1.0, 1.0));
            self.cursor += step;
        }

        let discard = ((self.cursor.floor() as isize) - RADIUS).max(0) as usize;
        if discard > 0 && discard <= self.history.len() {
            self.history.drain(..discard);
            self.cursor -= discard as f64;
        }

        out
    }

    pub fn finish(&mut self) -> Vec<f32> {
        let Some(&last_sample) = self.history.last() else {
            return Vec::new();
        };
        let tail = self.push(&[last_sample; FILTER_RADIUS], 1);
        self.history.clear();
        tail
    }
}
