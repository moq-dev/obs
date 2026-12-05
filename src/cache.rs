//! FLV and Enhanced-RTMP header cache and keyframe classifier.
//!
//! Caching the latest `onMetaData` script tag and video/audio sequence headers lets a new
//! RTMP or MoQ target attach to an already-live broadcast mid-stream and start cleanly on
//! the next video keyframe without disconnecting the broadcaster.

use std::collections::BTreeMap;

use moq_rtmp::{Message, MessageKind};

/// Hard upper bound on cached sequence headers per stream so a hostile publisher cannot
/// grow the cache without limit by inventing track IDs or FourCCs.
const MAX_CACHED_HEADERS: usize = 32;

const VIDEO_EX_HEADER: u8 = 0x80;
const VIDEO_CODEC_AVC: u8 = 7;
const FRAME_TYPE_KEY: u8 = 1;
const AVC_SEQUENCE_HEADER: u8 = 0;
const AVC_NALU: u8 = 1;

const VIDEO_PACKET_SEQUENCE_START: u8 = 0;
const VIDEO_PACKET_CODED_FRAMES: u8 = 1;
const VIDEO_PACKET_CODED_FRAMES_X: u8 = 3;
const VIDEO_PACKET_METADATA: u8 = 4;
const VIDEO_PACKET_MULTITRACK: u8 = 5;

const AUDIO_FORMAT_EX: u8 = 9;
const AUDIO_FORMAT_AAC: u8 = 10;
const AAC_SEQUENCE_HEADER: u8 = 0;
const AUDIO_PACKET_SEQUENCE_START: u8 = 0;
const AUDIO_PACKET_MULTICHANNEL_CONFIG: u8 = 4;
const AUDIO_PACKET_MULTITRACK: u8 = 5;

#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord)]
enum HeaderKey {
    VideoLegacy(u8),
    VideoExSequence([u8; 4]),
    VideoExMetadata([u8; 4]),
    VideoMultitrack(u8, u8),
    AudioLegacyAac,
    AudioExSequence([u8; 4]),
    AudioExMultichannel([u8; 4]),
    AudioMultitrack(u8, u8),
}

/// Cached stream initialization state for a single live RTMP publish.
#[derive(Default, Clone, Debug)]
pub struct HeaderCache {
    metadata: Option<Message>,
    video: BTreeMap<HeaderKey, Message>,
    audio: BTreeMap<HeaderKey, Message>,
}

impl HeaderCache {
    /// Inspect an incoming RTMP message and update the cache if it carries metadata or a
    /// video/audio sequence header.
    pub fn observe(&mut self, msg: &Message) {
        match msg.kind {
            MessageKind::Data => {
                if is_on_metadata(&msg.data) {
                    self.metadata = Some(msg.clone());
                }
            }
            MessageKind::Video => {
                if let Some(key) = video_header_key(&msg.data) {
                    insert_bounded(&mut self.video, key, msg.clone());
                }
            }
            MessageKind::Audio => {
                if let Some(key) = audio_header_key(&msg.data) {
                    insert_bounded(&mut self.audio, key, msg.clone());
                }
            }
            _ => {}
        }
    }

    /// Snapshot initialization messages in startup order: metadata, video sequence headers,
    /// then audio sequence headers.
    pub fn snapshot(&self) -> Vec<Message> {
        let mut out = Vec::with_capacity(1 + self.video.len() + self.audio.len());
        if let Some(meta) = &self.metadata {
            out.push(meta.clone());
        }
        out.extend(self.video.values().cloned());
        out.extend(self.audio.values().cloned());
        out
    }

    /// `true` once at least one video sequence header has been observed.
    pub fn has_video_header(&self) -> bool {
        !self.video.is_empty()
    }

    /// `true` once at least one audio sequence header has been observed.
    pub fn has_audio_header(&self) -> bool {
        !self.audio.is_empty()
    }

    /// `true` once `onMetaData` has been observed.
    pub fn has_metadata(&self) -> bool {
        self.metadata.is_some()
    }
}

fn insert_bounded(map: &mut BTreeMap<HeaderKey, Message>, key: HeaderKey, msg: Message) {
    if map.contains_key(&key) || map.len() < MAX_CACHED_HEADERS {
        map.insert(key, msg);
    }
}

/// Returns `true` if `msg` is a video keyframe (coded frame, not a sequence header).
pub fn is_video_keyframe(msg: &Message) -> bool {
    if msg.kind != MessageKind::Video || msg.data.is_empty() {
        return false;
    }
    let b0 = msg.data[0];
    if b0 & VIDEO_EX_HEADER == 0 {
        let frame_type = (b0 >> 4) & 0x0f;
        let codec_id = b0 & 0x0f;
        if frame_type != FRAME_TYPE_KEY {
            return false;
        }
        if codec_id == VIDEO_CODEC_AVC {
            return msg.data.get(1).copied() == Some(AVC_NALU);
        }
        true
    } else {
        let frame_type = (b0 >> 4) & 0x07;
        let packet_type = b0 & 0x0f;
        if frame_type != FRAME_TYPE_KEY {
            return false;
        }
        match packet_type {
            VIDEO_PACKET_CODED_FRAMES | VIDEO_PACKET_CODED_FRAMES_X => true,
            VIDEO_PACKET_MULTITRACK => {
                let Some(mt_byte) = msg.data.get(1).copied() else {
                    return false;
                };
                let inner = mt_byte & 0x0f;
                inner == VIDEO_PACKET_CODED_FRAMES || inner == VIDEO_PACKET_CODED_FRAMES_X
            }
            _ => false,
        }
    }
}

/// Returns `true` if `msg` is a video or audio sequence header or metadata tag.
pub fn is_sequence_header(msg: &Message) -> bool {
    match msg.kind {
        MessageKind::Video => video_header_key(&msg.data).is_some(),
        MessageKind::Audio => audio_header_key(&msg.data).is_some(),
        MessageKind::Data => is_on_metadata(&msg.data),
        _ => false,
    }
}

fn video_header_key(data: &[u8]) -> Option<HeaderKey> {
    let b0 = *data.first()?;
    if b0 & VIDEO_EX_HEADER == 0 {
        let codec_id = b0 & 0x0f;
        if codec_id == VIDEO_CODEC_AVC && data.get(1).copied() == Some(AVC_SEQUENCE_HEADER) {
            return Some(HeaderKey::VideoLegacy(codec_id));
        }
        return None;
    }
    let packet_type = b0 & 0x0f;
    match packet_type {
        VIDEO_PACKET_SEQUENCE_START if data.len() >= 5 => Some(HeaderKey::VideoExSequence([
            data[1], data[2], data[3], data[4],
        ])),
        VIDEO_PACKET_METADATA if data.len() >= 5 => Some(HeaderKey::VideoExMetadata([
            data[1], data[2], data[3], data[4],
        ])),
        VIDEO_PACKET_MULTITRACK if data.len() >= 2 => {
            let mt_byte = data[1];
            let mt_type = (mt_byte >> 4) & 0x0f;
            let inner = mt_byte & 0x0f;
            if inner == VIDEO_PACKET_SEQUENCE_START || inner == VIDEO_PACKET_METADATA {
                let track_id = multitrack_first_track_id(data, mt_type).unwrap_or(0);
                Some(HeaderKey::VideoMultitrack(inner, track_id))
            } else {
                None
            }
        }
        _ => None,
    }
}

fn audio_header_key(data: &[u8]) -> Option<HeaderKey> {
    let b0 = *data.first()?;
    let sound_format = (b0 >> 4) & 0x0f;
    if sound_format == AUDIO_FORMAT_AAC {
        return (data.get(1).copied() == Some(AAC_SEQUENCE_HEADER))
            .then_some(HeaderKey::AudioLegacyAac);
    }
    if sound_format != AUDIO_FORMAT_EX {
        return None;
    }
    let packet_type = b0 & 0x0f;
    match packet_type {
        AUDIO_PACKET_SEQUENCE_START if data.len() >= 5 => Some(HeaderKey::AudioExSequence([
            data[1], data[2], data[3], data[4],
        ])),
        AUDIO_PACKET_MULTICHANNEL_CONFIG if data.len() >= 5 => {
            Some(HeaderKey::AudioExMultichannel([
                data[1], data[2], data[3], data[4],
            ]))
        }
        AUDIO_PACKET_MULTITRACK if data.len() >= 2 => {
            let mt_byte = data[1];
            let mt_type = (mt_byte >> 4) & 0x0f;
            let inner = mt_byte & 0x0f;
            if inner == AUDIO_PACKET_SEQUENCE_START || inner == AUDIO_PACKET_MULTICHANNEL_CONFIG {
                let track_id = multitrack_first_track_id(data, mt_type).unwrap_or(0);
                Some(HeaderKey::AudioMultitrack(inner, track_id))
            } else {
                None
            }
        }
        _ => None,
    }
}

/// Extract the first track ID from an E-RTMP multitrack payload for cache keying:
/// - `OneTrack` (0) / `ManyTracks` (1): `[ex, mt, fourcc(4), track_id, ...]`
/// - `ManyTracksManyCodecs` (2): `[ex, mt, fourcc(4), track_id, ...]`
fn multitrack_first_track_id(data: &[u8], _mt_type: u8) -> Option<u8> {
    data.get(6).copied()
}

/// Recognize an AMF0 `onMetaData` or `@setDataFrame("onMetaData", ...)` data message without
/// caching transient cue points or captions (`onCaptionInfo`, `onCuePoint`).
fn is_on_metadata(data: &[u8]) -> bool {
    let Some((first, rest)) = read_amf0_string(data) else {
        return false;
    };
    if first == "onMetaData" {
        return true;
    }
    if first == "@setDataFrame" {
        return read_amf0_string(rest).is_some_and(|(second, _)| second == "onMetaData");
    }
    false
}

fn read_amf0_string(data: &[u8]) -> Option<(&str, &[u8])> {
    if data.len() < 3 || data[0] != 0x02 {
        return None;
    }
    let len = u16::from_be_bytes([data[1], data[2]]) as usize;
    let body = data.get(3..3 + len)?;
    let s = std::str::from_utf8(body).ok()?;
    Some((s, &data[3 + len..]))
}

#[cfg(test)]
mod tests {
    use super::*;
    use bytes::Bytes;

    fn amf0_str(s: &str) -> Vec<u8> {
        let mut out = vec![0x02];
        out.extend_from_slice(&(s.len() as u16).to_be_bytes());
        out.extend_from_slice(s.as_bytes());
        out
    }

    #[test]
    fn caches_legacy_avc_aac_and_metadata_without_captions() {
        let mut cache = HeaderCache::default();

        let mut meta = amf0_str("@setDataFrame");
        meta.extend_from_slice(&amf0_str("onMetaData"));
        let meta_msg = Message::new(MessageKind::Data, Bytes::from(meta), 0);

        let caption_msg = Message::new(
            MessageKind::Data,
            Bytes::from(amf0_str("onCaptionInfo")),
            100,
        );
        let vseq = Message::new(
            MessageKind::Video,
            Bytes::from_static(&[0x17, 0x00, 0, 0, 0, 1]),
            0,
        );
        let vkey = Message::new(
            MessageKind::Video,
            Bytes::from_static(&[0x17, 0x01, 0, 0, 0, 9]),
            33,
        );
        let vinter = Message::new(
            MessageKind::Video,
            Bytes::from_static(&[0x27, 0x01, 0, 0, 0, 8]),
            66,
        );
        let aseq = Message::new(
            MessageKind::Audio,
            Bytes::from_static(&[0xaf, 0x00, 0x12, 0x10]),
            0,
        );
        let araw = Message::new(
            MessageKind::Audio,
            Bytes::from_static(&[0xaf, 0x01, 0xff]),
            21,
        );

        for msg in [&meta_msg, &caption_msg, &vseq, &vkey, &vinter, &aseq, &araw] {
            cache.observe(msg);
        }

        assert!(is_video_keyframe(&vkey));
        assert!(!is_video_keyframe(&vseq));
        assert!(!is_video_keyframe(&vinter));
        assert!(!is_video_keyframe(&aseq));

        assert!(cache.has_metadata());
        assert!(cache.has_video_header());
        assert!(cache.has_audio_header());

        let snap = cache.snapshot();
        assert_eq!(snap, vec![meta_msg, vseq, aseq]);
    }

    #[test]
    fn classifies_enhanced_rtmp_hevc_and_opus() {
        let mut cache = HeaderCache::default();
        // Ex-video SequenceStart for hvc1: high bit | keyframe(1) | SequenceStart(0) = 0x90
        let hevc_seq = Message::new(
            MessageKind::Video,
            Bytes::from_static(&[0x90, b'h', b'v', b'c', b'1', 0x01]),
            0,
        );
        // Ex-video CodedFramesX keyframe: 0x80 | (1 << 4) | 3 = 0x93
        let hevc_key = Message::new(
            MessageKind::Video,
            Bytes::from_static(&[0x93, b'h', b'v', b'c', b'1', 0xaa]),
            40,
        );
        // Ex-video CodedFramesX inter: 0x80 | (2 << 4) | 3 = 0xa3
        let hevc_inter = Message::new(
            MessageKind::Video,
            Bytes::from_static(&[0xa3, b'h', b'v', b'c', b'1', 0xbb]),
            80,
        );
        // Ex-audio SequenceStart for Opus: (9 << 4) | 0 = 0x90
        let opus_seq = Message::new(
            MessageKind::Audio,
            Bytes::from_static(&[0x90, b'O', b'p', b'u', b's', 0x01]),
            0,
        );

        cache.observe(&hevc_seq);
        cache.observe(&hevc_key);
        cache.observe(&hevc_inter);
        cache.observe(&opus_seq);

        assert!(is_video_keyframe(&hevc_key));
        assert!(!is_video_keyframe(&hevc_seq));
        assert!(!is_video_keyframe(&hevc_inter));
        assert_eq!(cache.snapshot(), vec![hevc_seq, opus_seq]);
    }
}
