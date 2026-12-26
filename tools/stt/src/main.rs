// zoominator-stt <video or audio file>
//
// Writes the Persian words spoken in the file to stdout as SubRip, one cue per word. It reads that one file and
// does nothing else: no network, no other files, no keyboard or clipboard.
//
// Derived from src/asr/file.rs, engine.rs and worker.rs of dictor-fa (https://github.com/Nassami1/dictor-fa),
// GPL-3.0-or-later. DICTOR_DIR is its source tree, set at build time.
//
// SPDX-License-Identifier: GPL-3.0-or-later

use std::fs::File;
use std::io::{Read, Write};
use std::path::Path;

use symphonia::core::codecs::audio::AudioDecoderOptions;
use symphonia::core::codecs::registry::CodecRegistry;
use symphonia::core::common::Tier;
use symphonia::core::formats::{FormatOptions, TrackType, probe::Hint};
use symphonia::core::io::MediaSourceStream;
use tinyasr::{Event, Files, Models, Options, Session, Word};

#[allow(dead_code)]
mod resample {
    include!(concat!(env!("DICTOR_DIR"), "/src/audio/resample.rs"));
}

const ASR: &[u8] = include_bytes!(concat!(env!("DICTOR_DIR"), "/assets/models/en-fa.tzf.gz"));
const VAD: &[u8] = include_bytes!(concat!(env!("DICTOR_DIR"), "/assets/models/silero_vad.onnx.gz"));

fn unpack(packed: &[u8]) -> Result<Vec<u8>, String> {
    let mut out = Vec::new();
    flate2::read::GzDecoder::new(packed)
        .read_to_end(&mut out)
        .map_err(|error| format!("The built-in model is damaged: {error}"))?;
    Ok(out)
}

fn keep(words: &mut Vec<Word>, events: Vec<Event>) {
    for event in events {
        if let Event::Commit(new) = event {
            for word in new {
                match words.last_mut() {
                    // A piece of the word before it (an ending or a punctuation mark).
                    Some(last) if word.join => {
                        last.text.push_str(&word.text);
                        last.end = word.end;
                    }
                    _ => words.push(word),
                }
            }
        }
    }
}

fn transcribe(path: &Path) -> Result<Vec<Word>, String> {
    let file = File::open(path).map_err(|error| format!("Could not open file: {error}"))?;
    let stream = MediaSourceStream::new(Box::new(file), Default::default());
    let mut hint = Hint::new();
    if let Some(extension) = path.extension().and_then(|extension| extension.to_str()) {
        hint.with_extension(extension);
    }
    let mut format = symphonia::default::get_probe()
        .probe(&hint, stream, FormatOptions::default(), Default::default())
        .map_err(|error| format!("Audio file unsupported or damaged: {error}"))?;
    let track = format
        .default_track(TrackType::Audio)
        .ok_or("No audio track in this file.")?;
    let params = track
        .codec_params
        .as_ref()
        .and_then(|params| params.audio())
        .ok_or("Audio codec could not be determined.")?;
    let track_id = track.id;
    let mut codecs = CodecRegistry::new();
    symphonia::default::register_enabled_codecs(&mut codecs);
    codecs.register_audio_decoder_at_tier::<symphonia_opus::OpusDecoder>(Tier::Fallback);
    let mut decoder = codecs
        .make_audio_decoder(params, &AudioDecoderOptions::default())
        .map_err(|error| format!("Unsupported audio codec: {error}"))?;

    let cores = std::thread::available_parallelism().map_or(4, |n| n.get());
    let (asr, vad) = (unpack(ASR)?, unpack(VAD)?);
    let mut models = Models::load(Files { asr: &asr, vad: &vad })
        .map_err(|error| format!("Could not load the model: {error}"))?;
    // One core is left free for everything else on the computer.
    models.set_threads(cores.saturating_sub(1).clamp(1, 4));
    let started = std::time::Instant::now();
    let mut session = Session::new(
        &models,
        &["fa"],
        Options {
            start_lang: "fa".to_string(),
            clock: Some(Box::new(move || started.elapsed().as_secs_f64())),
            decode_rtf: 0.1,
            beam: tinyasr::DEFAULT_BEAM,
            low_cpu: cores <= 4,
        },
    );

    let mut words = Vec::new();
    let mut samples = Vec::<f32>::new();
    let mut filter: Option<(u32, resample::Resampler16k)> = None;
    while let Some(packet) = format
        .next_packet()
        .map_err(|error| format!("Could not read audio track: {error}"))?
    {
        if packet.track_id != track_id {
            continue;
        }
        let audio = decoder
            .decode(&packet)
            .map_err(|error| format!("Could not decode audio: {error}"))?;
        let rate = audio.spec().rate();
        let channels = audio.spec().channels().count();
        if !(1..=32).contains(&channels) || !(8_000..=384_000).contains(&rate) {
            return Err("Only 1-32 channels at 8-384 kHz are supported.".into());
        }
        if filter.as_ref().is_some_and(|(previous, _)| *previous != rate)
            && let Some((_, mut previous)) = filter.take()
        {
            keep(&mut words, session.push(&previous.finish()));
        }
        let (_, resampler) =
            filter.get_or_insert_with(|| (rate, resample::Resampler16k::new(rate)));
        samples.clear();
        audio.copy_to_vec_interleaved(&mut samples);
        for sample in &mut samples {
            if !sample.is_finite() {
                *sample = 0.0;
            }
        }
        for chunk in samples.chunks((rate as usize / 25) * channels) {
            let (pcm, _) = resampler.push(chunk, channels);
            keep(&mut words, session.push(&pcm));
        }
    }
    if let Some((_, resampler)) = &mut filter {
        keep(&mut words, session.push(&resampler.finish()));
        keep(&mut words, session.finish());
    }
    Ok(words)
}

fn stamp(seconds: f32) -> String {
    let ms = (seconds.max(0.0) * 1000.0).round() as u64;
    format!(
        "{:02}:{:02}:{:02},{:03}",
        ms / 3_600_000,
        ms / 60_000 % 60,
        ms / 1_000 % 60,
        ms % 1_000
    )
}

fn main() {
    let Some(path) = std::env::args_os().nth(1) else {
        eprintln!("usage: zoominator-stt <file>");
        std::process::exit(2);
    };
    match transcribe(Path::new(&path)) {
        Ok(words) => {
            let mut out = std::io::stdout().lock();
            for (number, word) in words.iter().enumerate() {
                let end = word.end.max(word.start + 0.04);
                // A closed pipe (the window was shut) is not an error worth reporting.
                let _ = write!(
                    out,
                    "{}\n{} --> {}\n{}\n\n",
                    number + 1,
                    stamp(word.start),
                    stamp(end),
                    word.text
                );
            }
        }
        Err(error) => {
            eprintln!("{error}");
            std::process::exit(1);
        }
    }
}
