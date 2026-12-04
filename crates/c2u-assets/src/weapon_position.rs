//! Reads the scanline EXR position maps produced by Source2Viewer.

use crate::weapon_export::invalid_data;
use flate2::read::ZlibDecoder;
use std::fs;
use std::io::{self, Read};
use std::path::Path;

pub(super) struct PositionMap {
    width: usize,
    height: usize,
    pixels: Vec<[f32; 3]>,
}

impl PositionMap {
    pub(super) fn read(path: &Path) -> io::Result<Self> {
        decode(&fs::read(path)?)
    }

    pub(super) fn sample(&self, uv: [f32; 2]) -> [f32; 3] {
        let [x, y] = uv;
        let axis = |p: f32, extent: usize| {
            let texel = (p * extent as f32 - 0.5).clamp(0.0, (extent - 1) as f32);
            let lo = texel as usize;
            (lo, (lo + 1).min(extent - 1), texel.fract())
        };
        let (x0, x1, tx) = axis(x, self.width);
        let (y0, y1, ty) = axis(y, self.height);
        let lerp = |a, b, t| a * (1.0 - t) + b * t;
        std::array::from_fn(|c| {
            lerp(
                lerp(
                    self.pixels[y0 * self.width + x0][c],
                    self.pixels[y0 * self.width + x1][c],
                    tx,
                ),
                lerp(
                    self.pixels[y1 * self.width + x0][c],
                    self.pixels[y1 * self.width + x1][c],
                    tx,
                ),
                ty,
            )
        })
    }
}

fn exr_error() -> io::Error {
    invalid_data("invalid or unsupported Source2Viewer position EXR")
}

fn take<'a>(input: &mut &'a [u8], len: usize) -> io::Result<&'a [u8]> {
    let (value, rest) = input.split_at_checked(len).ok_or_else(exr_error)?;
    *input = rest;
    Ok(value)
}

fn string<'a>(input: &mut &'a [u8]) -> io::Result<&'a [u8]> {
    let size = input.iter().position(|&b| b == 0).ok_or_else(exr_error)?;
    Ok(&take(input, size + 1)?[..size])
}

fn u32_le(input: &mut &[u8]) -> io::Result<u32> {
    Ok(u32::from_le_bytes(take(input, 4)?.try_into().unwrap()))
}

fn decode(file: &[u8]) -> io::Result<PositionMap> {
    let mut header = file;
    if u32_le(&mut header)? != 20_000_630 || u32_le(&mut header)? != 2 {
        return Err(exr_error());
    }
    let (mut compression, mut window, mut channels) = (None, None, Vec::new());
    loop {
        let name = string(&mut header)?;
        if name.is_empty() {
            break;
        }
        let kind = string(&mut header)?;
        let length = u32_le(&mut header)? as usize;
        let mut data = take(&mut header, length)?;
        match (name, kind) {
            (b"compression", b"compression") if data.len() == 1 => compression = Some(data[0]),
            (b"dataWindow", b"box2i") if data.len() == 16 => {
                let x0 = u32_le(&mut data)?;
                let y0 = u32_le(&mut data)?;
                let x1 = u32_le(&mut data)?;
                let y1 = u32_le(&mut data)?;
                if x0 != 0 || y0 != 0 || x1 >= 4096 || y1 >= 4096 {
                    return Err(exr_error());
                }
                window = Some((x1 as usize + 1, y1 as usize + 1));
            }
            (b"channels", b"chlist") => loop {
                let name = string(&mut data)?;
                if name.is_empty() {
                    break;
                }
                let index = match name {
                    b"R" => Some(0),
                    b"G" => Some(1),
                    b"B" => Some(2),
                    b"A" => None,
                    _ => return Err(exr_error()),
                };
                if channels.contains(&index) || u32_le(&mut data)? != 1 {
                    return Err(exr_error());
                }
                take(&mut data, 4)?; // linear flag and reserved bytes
                if u32_le(&mut data)? != 1 || u32_le(&mut data)? != 1 {
                    return Err(exr_error());
                }
                channels.push(index);
            },
            _ => {}
        }
    }
    let (width, height) = window.ok_or_else(exr_error)?;
    if !(0..3).all(|c| channels.contains(&Some(c))) {
        return Err(exr_error());
    }
    let lines = match compression {
        Some(3) => 16,
        Some(0 | 2) => 1,
        _ => return Err(exr_error()),
    };
    let mut pixels = vec![[0.0; 3]; width * height];
    let mut seen = vec![false; height.div_ceil(lines)];
    for _ in 0..seen.len() {
        let offset = u64::from_le_bytes(take(&mut header, 8)?.try_into().unwrap());
        let mut block = file
            .get(usize::try_from(offset).map_err(|_| exr_error())?..)
            .ok_or_else(exr_error)?;
        let y = u32_le(&mut block)? as usize;
        let len = u32_le(&mut block)? as usize;
        if y >= height || y % lines != 0 || std::mem::replace(&mut seen[y / lines], true) {
            return Err(exr_error());
        }
        let rows = lines.min(height - y);
        let raw_len = rows * width * channels.len() * 2;
        let packed = take(&mut block, len)?;
        let decoded;
        let mut raw = if len == raw_len {
            packed
        } else if compression != Some(0) && len < raw_len {
            decoded = unzip(packed, raw_len)?;
            &decoded
        } else {
            return Err(exr_error());
        };
        for row in pixels[y * width..(y + rows) * width].chunks_exact_mut(width) {
            for &channel in &channels {
                let plane = take(&mut raw, width * 2)?;
                if let Some(c) = channel {
                    for (pixel, bytes) in row.iter_mut().zip(plane.chunks_exact(2)) {
                        pixel[c] = half_to_float(u16::from_le_bytes([bytes[0], bytes[1]]))?;
                    }
                }
            }
        }
    }
    Ok(PositionMap {
        width,
        height,
        pixels,
    })
}

fn unzip(packed: &[u8], len: usize) -> io::Result<Vec<u8>> {
    let mut predicted = Vec::with_capacity(len);
    ZlibDecoder::new(packed)
        .take((len + 1) as u64)
        .read_to_end(&mut predicted)?;
    if predicted.len() != len {
        return Err(exr_error());
    }
    // OpenEXR ZIP applies a byte predictor after separating even/odd bytes.
    let mut previous = predicted[0];
    for byte in &mut predicted[1..] {
        previous = previous.wrapping_add(*byte).wrapping_sub(128);
        *byte = previous;
    }
    let (even, odd) = predicted.split_at(len.div_ceil(2));
    Ok(even
        .iter()
        .zip(odd)
        .flat_map(|(&lo, &hi)| [lo, hi])
        .collect())
}

fn half_to_float(bits: u16) -> io::Result<f32> {
    let sign = if bits & 0x8000 == 0 { 1.0 } else { -1.0 };
    let mantissa = u32::from(bits & 0x03ff);
    let exponent = i32::from((bits >> 10) & 31);
    match exponent {
        0 => Ok(sign * (mantissa as f32) * (1.0 / (1u32 << 24) as f32)),
        31 => Err(exr_error()),
        _ => Ok(f32::from_bits(
            (u32::from(bits & 0x8000) << 16) | (((exponent + 112) as u32) << 23) | (mantissa << 13),
        )),
    }
}
