// zoominator-stt <video or audio file> [fa|en-fa]
//
// The second argument picks the model: "fa" (Persian only, the default) or "en-fa" (Persian and English, which also
// writes punctuation). The speech is taken as Persian with either.
//
// Writes the Persian words spoken in the file to stdout as SubRip, one cue per word. It reads that one file and
// does nothing else: no network, no other files, no keyboard or clipboard.
//
// The recognizer and its Persian model are tinyasr (https://github.com/dkaraush/tinyasr), GPL-3.0-or-later. The
// audio reading is derived from src/asr/file.rs of dictor-fa (https://github.com/Nassami1/dictor-fa), GPL-3.0-or-later.
// TINYASR_DIR is the tinyasr source tree, set at build time.
//
// SPDX-License-Identifier: GPL-3.0-or-later

mod resample;

use std::fs::File;
use std::io::{Read, Write};
use std::path::Path;

use symphonia::core::codecs::audio::AudioDecoderOptions;
use symphonia::core::codecs::registry::CodecRegistry;
use symphonia::core::common::Tier;
use symphonia::core::formats::{FormatOptions, TrackType, probe::Hint};
use symphonia::core::io::MediaSourceStream;
use tinyasr::{DEFAULT_BEAM, Files, Models, Transcription, Word};

const PERSIAN: &[u8] = include_bytes!(concat!(env!("TINYASR_DIR"), "/models/fa.tzf.gz"));
const PERSIAN_ENGLISH: &[u8] = include_bytes!(concat!(env!("TINYASR_DIR"), "/models/en-fa.tzf.gz"));
const VAD: &[u8] = include_bytes!(concat!(env!("TINYASR_DIR"), "/models/silero_vad.onnx.gz"));

fn unpack(packed: &[u8]) -> Result<Vec<u8>, String> {
    let mut out = Vec::new();
    flate2::read::GzDecoder::new(packed)
        .read_to_end(&mut out)
        .map_err(|error| format!("The built-in model is damaged: {error}"))?;
    Ok(out)
}

// Takes the pieces (cut at pauses) that are ready.
fn keep(words: &mut Vec<Word>, recognizer: &mut Transcription) {
    for piece in recognizer {
        for word in piece {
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

fn transcribe(path: &Path, model: &[u8]) -> Result<Vec<Word>, String> {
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
    let (asr, vad) = (unpack(model)?, unpack(VAD)?);
    let mut models = Models::load(Files { asr: &asr, vad: &vad })
        .map_err(|error| format!("Could not load the model: {error}"))?;
    // One core is left free for everything else on the computer.
    models.set_threads(cores.saturating_sub(1).clamp(1, 4));
    // The whole sentence is known when it is decoded, which is more accurate than following live speech.
    let mut recognizer = Transcription::new(&models, "fa", DEFAULT_BEAM)
        .map_err(|error| format!("Could not start recognition: {error}"))?;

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
            recognizer.push(&previous.finish());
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
            recognizer.push(&resampler.push(chunk, channels));
            keep(&mut words, &mut recognizer);
        }
    }
    if let Some((_, resampler)) = &mut filter {
        recognizer.push(&resampler.finish());
    }
    recognizer.finish();
    keep(&mut words, &mut recognizer);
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
    let mut args = std::env::args_os().skip(1);
    let path = args.next();
    let model = match args.next().as_ref().map(|name| name.to_str()) {
        None | Some(Some("fa")) => Some(PERSIAN),
        Some(Some("en-fa")) => Some(PERSIAN_ENGLISH),
        _ => None,
    };
    let (Some(path), Some(model)) = (path, model) else {
        eprintln!("usage: zoominator-stt <file> [fa|en-fa]");
        std::process::exit(2);
    };
    match transcribe(Path::new(&path), model) {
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
