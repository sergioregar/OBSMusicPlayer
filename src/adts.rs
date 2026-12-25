use symphonia::core::audio::{Channels, SampleBuffer};
use symphonia::core::codecs::{CodecParameters, Decoder, DecoderOptions, CODEC_TYPE_AAC};
use symphonia::core::errors::Error as SymphoniaError;
use symphonia::core::formats::{FormatOptions, Packet};
use symphonia::core::io::MediaSourceStream;
use symphonia::core::meta::MetadataOptions;
use symphonia::core::probe::Hint;

/// Standard MPEG-4 AAC sampling frequency table indexed by ADTS 4-bit index.
const ADTS_SAMPLE_RATES: [u32; 13] = [
    96_000, 88_200, 64_000, 48_000, 44_100, 32_000, 24_000, 22_050, 16_000, 12_000, 11_025, 8_000,
    7_350,
];

/// Decoded interleaved stereo/mono f32 PCM chunk.
pub struct DecodedPcm {
    pub samples: Vec<f32>,
    pub sample_rate: u32,
    pub channels: u16,
}

/// Skip a leading ID3v2 tag (used by Apple HLS packed-audio segments) if present.
pub fn skip_id3v2(data: &[u8]) -> usize {
    let mut pos = 0;
    while pos + 10 <= data.len() && &data[pos..pos + 3] == b"ID3" {
        let size = (((data[pos + 6] & 0x7F) as usize) << 21)
            | (((data[pos + 7] & 0x7F) as usize) << 14)
            | (((data[pos + 8] & 0x7F) as usize) << 7)
            | ((data[pos + 9] & 0x7F) as usize);
        let flags = data[pos + 5];
        let footer = if (flags & 0x10) != 0 { 10 } else { 0 };
        let next = pos.saturating_add(10).saturating_add(size).saturating_add(footer);
        if next <= pos || next > data.len() {
            break;
        }
        pos = next;
    }
    pos
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AdtsHeader {
    pub profile: u8,       // MPEG-4 AudioObjectType (2 = AAC-LC)
    pub sr_idx: u8,        // 0..12
    pub sample_rate: u32,  // Hz
    pub channels: u16,     // 1..7
    pub header_len: usize, // 7 or 9 bytes
    pub frame_len: usize,  // total frame length including header
}

impl AdtsHeader {
    pub fn parse(buf: &[u8]) -> Option<Self> {
        if buf.len() < 7 {
            return None;
        }
        // 12-bit syncword 0xFFF
        if buf[0] != 0xFF || (buf[1] & 0xF0) != 0xF0 {
            return None;
        }
        let no_crc = (buf[1] & 0x01) != 0;
        let header_len = if no_crc { 7 } else { 9 };
        let profile = ((buf[2] >> 6) & 0x03) + 1;
        let sr_idx = (buf[2] >> 2) & 0x0F;
        let sample_rate = *ADTS_SAMPLE_RATES.get(sr_idx as usize)?;
        let ch_cfg = (((buf[2] & 0x01) << 2) | ((buf[3] >> 6) & 0x03)) as u16;
        let channels = match ch_cfg {
            0 => 2, // fallback to stereo when signaled in-band
            1..=6 => ch_cfg,
            7 => 8,
            _ => return None,
        };
        let frame_len = (((buf[3] & 0x03) as usize) << 11)
            | ((buf[4] as usize) << 3)
            | (((buf[5] >> 5) & 0x07) as usize);

        if frame_len <= header_len || frame_len > buf.len() {
            return None;
        }

        Some(Self {
            profile,
            sr_idx,
            sample_rate,
            channels,
            header_len,
            frame_len,
        })
    }

    pub fn audio_specific_config(&self) -> [u8; 2] {
        let ch = (self.channels.min(7)) as u8;
        let b0 = (self.profile << 3) | (self.sr_idx >> 1);
        let b1 = ((self.sr_idx & 1) << 7) | (ch << 3);
        [b0, b1]
    }
}

/// Persistent AAC decoder across consecutive HLS packed-audio (ID3 + ADTS) segments.
pub struct PackedAdtsDecoder {
    decoder: Option<Box<dyn Decoder>>,
    active_asc: [u8; 2],
    sample_rate: u32,
    channels: u16,
    frame_counter: u64,
}

impl PackedAdtsDecoder {
    pub fn new() -> Self {
        Self {
            decoder: None,
            active_asc: [0, 0],
            sample_rate: 44_100,
            channels: 2,
            frame_counter: 0,
        }
    }

    pub fn reset(&mut self) {
        if let Some(dec) = self.decoder.as_mut() {
            dec.reset();
        }
        self.frame_counter = 0;
    }

    fn ensure_decoder(&mut self, hdr: &AdtsHeader) -> Result<(), String> {
        let asc = hdr.audio_specific_config();
        if self.decoder.is_some() && self.active_asc == asc {
            return Ok(());
        }

        let mut params = CodecParameters::new();
        params
            .for_codec(CODEC_TYPE_AAC)
            .with_sample_rate(hdr.sample_rate)
            .with_extra_data(Box::new(asc));
        if hdr.channels == 1 {
            params.with_channels(Channels::FRONT_LEFT);
        } else {
            params.with_channels(Channels::FRONT_LEFT | Channels::FRONT_RIGHT);
        }

        let dec = symphonia::default::get_codecs()
            .make(&params, &DecoderOptions::default())
            .map_err(|e| format!("AAC decoder init failed: {e}"))?;

        self.decoder = Some(dec);
        self.active_asc = asc;
        self.sample_rate = hdr.sample_rate;
        self.channels = hdr.channels;
        Ok(())
    }

    /// Decode an entire HLS packed-audio segment (ID3v2 + ADTS frames) into interleaved f32 PCM.
    /// Calls `on_chunk` for each decoded AAC frame (1024 samples) so playback can pause/stop immediately.
    pub fn decode_segment<F>(&mut self, bytes: &[u8], mut on_chunk: F) -> Result<(), String>
    where
        F: FnMut(DecodedPcm) -> bool,
    {
        let mut pos = skip_id3v2(bytes);
        let mut sample_buf: Option<SampleBuffer<f32>> = None;

        while pos + 7 <= bytes.len() {
            // Find next ADTS syncword 0xFFF
            if bytes[pos] != 0xFF || (bytes[pos + 1] & 0xF0) != 0xF0 {
                pos += 1;
                continue;
            }
            let Some(hdr) = AdtsHeader::parse(&bytes[pos..]) else {
                pos += 1;
                continue;
            };

            self.ensure_decoder(&hdr)?;
            let payload = &bytes[pos + hdr.header_len..pos + hdr.frame_len];
            let ts = self.frame_counter * 1024;
            self.frame_counter += 1;
            let pkt = Packet::new_from_slice(0, ts, 1024, payload);

            let dec = self.decoder.as_mut().unwrap();
            match dec.decode(&pkt) {
                Ok(decoded) => {
                    let spec = *decoded.spec();
                    let ch = spec.channels.count().max(1) as u16;
                    let sr = spec.rate;
                    let cap = decoded.capacity() as u64;
                    let sb = sample_buf.get_or_insert_with(|| SampleBuffer::<f32>::new(cap, spec));
                    sb.copy_interleaved_ref(decoded);
                    let pcm = DecodedPcm {
                        samples: sb.samples().to_vec(),
                        sample_rate: sr,
                        channels: ch,
                    };
                    if !pcm.samples.is_empty() && !on_chunk(pcm) {
                        return Ok(());
                    }
                }
                Err(SymphoniaError::DecodeError(_)) => {
                    // Skip a damaged ADTS frame without aborting the track.
                }
                Err(e) => {
                    return Err(format!("AAC decode error: {e}"));
                }
            }

            pos += hdr.frame_len;
        }

        Ok(())
    }
}

/// Decode a complete MP4/M4A audio buffer (fallback path for tracks without HLS manifests).
pub fn decode_mp4_buffer<F>(bytes: Vec<u8>, start_sec: f64, mut on_chunk: F) -> Result<(), String>
where
    F: FnMut(DecodedPcm) -> bool,
{
    let cursor = std::io::Cursor::new(bytes);
    let mss = MediaSourceStream::new(Box::new(cursor), Default::default());
    let mut hint = Hint::new();
    hint.with_extension("m4a");

    let probed = symphonia::default::get_probe()
        .format(
            &hint,
            mss,
            &FormatOptions::default(),
            &MetadataOptions::default(),
        )
        .map_err(|e| format!("MP4 probe failed: {e}"))?;

    let mut format = probed.format;
    let track = format
        .default_track()
        .ok_or_else(|| "No audio track in MP4 stream".to_string())?;
    let track_id = track.id;
    let codec_params = track.codec_params.clone();
    let sample_rate_hint = codec_params.sample_rate.unwrap_or(44_100);

    let mut decoder = symphonia::default::get_codecs()
        .make(&codec_params, &DecoderOptions::default())
        .map_err(|e| format!("MP4 codec init failed: {e}"))?;

    let skip_frames = if start_sec > 0.5 {
        (start_sec * sample_rate_hint as f64) as u64
    } else {
        0
    };
    let mut emitted_frames = 0u64;
    let mut sample_buf: Option<SampleBuffer<f32>> = None;

    loop {
        let packet = match format.next_packet() {
            Ok(p) => p,
            Err(SymphoniaError::IoError(e)) if e.kind() == std::io::ErrorKind::UnexpectedEof => {
                break;
            }
            Err(SymphoniaError::ResetRequired) => {
                decoder.reset();
                continue;
            }
            Err(e) => return Err(format!("MP4 read error: {e}")),
        };

        if packet.track_id() != track_id {
            continue;
        }

        match decoder.decode(&packet) {
            Ok(decoded) => {
                let spec = *decoded.spec();
                let ch = spec.channels.count().max(1) as u16;
                let sr = spec.rate;
                let frame_count = decoded.frames() as u64;

                if emitted_frames + frame_count <= skip_frames {
                    emitted_frames += frame_count;
                    continue;
                }
                emitted_frames += frame_count;

                let cap = decoded.capacity() as u64;
                let sb = sample_buf.get_or_insert_with(|| SampleBuffer::<f32>::new(cap, spec));
                sb.copy_interleaved_ref(decoded);
                let pcm = DecodedPcm {
                    samples: sb.samples().to_vec(),
                    sample_rate: sr,
                    channels: ch,
                };
                if !pcm.samples.is_empty() && !on_chunk(pcm) {
                    break;
                }
            }
            Err(SymphoniaError::DecodeError(_)) => continue,
            Err(e) => return Err(format!("MP4 decode error: {e}")),
        }
    }

    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn skips_id3v2_header_and_parses_adts_header() {
        // ID3v2.3 header declaring 4-byte body (total 14 bytes) followed by a 7-byte ADTS header + 2 payload bytes
        let mut buf = vec![
            b'I', b'D', b'3', 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0xAA, 0xBB, 0xCC, 0xDD,
        ];
        // ADTS: MPEG-4, no CRC, profile=AAC-LC (1 -> +1=2), sr_idx=4 (44100), ch=2, frame_len=9
        let frame_len: u16 = 9;
        let b0 = 0xFF;
        let b1 = 0xF1; // sync + MPEG-4 + no CRC
        let b2 = (1 << 6) | (4 << 2) | 0; // AAC-LC, 44100 Hz, ch top bit 0
        let b3 = (2 << 6) | ((frame_len >> 11) as u8 & 0x03);
        let b4 = ((frame_len >> 3) & 0xFF) as u8;
        let b5 = ((frame_len & 0x07) as u8) << 5 | 0x1F;
        let b6 = 0xFC;
        buf.extend_from_slice(&[b0, b1, b2, b3, b4, b5, b6, 0x01, 0x02]);

        let off = skip_id3v2(&buf);
        assert_eq!(off, 14);
        let hdr = AdtsHeader::parse(&buf[off..]).expect("valid ADTS header");
        assert_eq!(hdr.profile, 2);
        assert_eq!(hdr.sample_rate, 44_100);
        assert_eq!(hdr.channels, 2);
        assert_eq!(hdr.header_len, 7);
        assert_eq!(hdr.frame_len, 9);
        assert_eq!(hdr.audio_specific_config(), [0x12, 0x10]);
    }
}
