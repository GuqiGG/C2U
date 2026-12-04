use super::*;
use std::fs;
use std::path::PathBuf;
use std::sync::atomic::{AtomicUsize, Ordering};

struct Fixture(PathBuf);

impl Fixture {
    fn new() -> Self {
        static NEXT: AtomicUsize = AtomicUsize::new(0);
        let dir = std::env::temp_dir().join(format!(
            "c2u-height-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed),
        ));
        fs::create_dir(&dir).unwrap();
        Self(dir)
    }

    fn png(&self, name: &str, width: u32, height: u32, color: png::ColorType, data: &[u8]) {
        let mut encoder =
            png::Encoder::new(File::create(self.0.join(name)).unwrap(), width, height);
        encoder.set_color(color);
        let mut writer = encoder.write_header().unwrap();
        writer.write_image_data(data).unwrap();
        writer.finish().unwrap();
    }

    fn orm_pixels(&self, doc: &Value, material: usize) -> (png::OutputInfo, Vec<u8>) {
        let info = &doc["materials"][material]["pbrMetallicRoughness"]["metallicRoughnessTexture"];
        let uri = png_uri(doc, texture_index(info).unwrap()).unwrap();
        read_png(&self.0.join(uri), true).unwrap()
    }
}

impl Drop for Fixture {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn pattern(vertical: bool) -> Vec<u8> {
    (0..16)
        .flat_map(|y| {
            (0..16).map(move |x| {
                let coord = if vertical { y } else { x };
                if (4..12).contains(&coord) { 255 } else { 0 }
            })
        })
        .collect()
}

#[test]
fn shares_identical_variants_and_preserves_orm_and_unaligned_materials() {
    let f = Fixture::new();
    f.png(
        "horizontal.png",
        16,
        16,
        png::ColorType::Grayscale,
        &pattern(false),
    );
    f.png(
        "vertical.png",
        16,
        16,
        png::ColorType::Grayscale,
        &pattern(true),
    );
    f.png("orm.png", 1, 1, png::ColorType::Rgba, &[13, 87, 211, 47]);
    f.png("flat.png", 1, 1, png::ColorType::Rgb, &[127, 128, 255]);
    let mut doc = json!({
        "images": [{"uri":"horizontal.png"}, {"uri":"vertical.png"}, {"uri":"orm.png"}, {"uri":"flat.png"}],
        "textures": [{"source":0}, {"source":1}, {"source":2}, {"source":3}],
        "materials": [
            {"pbrMetallicRoughness": {"baseColorTexture":{"index":0}, "metallicRoughnessTexture":{"index":2}}, "occlusionTexture":{"index":2,"strength":0.7}},
            {"pbrMetallicRoughness": {"baseColorTexture":{"index":0}, "metallicRoughnessTexture":{"index":2}}},
            {"pbrMetallicRoughness": {"baseColorTexture":{"index":1}, "metallicRoughnessTexture":{"index":2}}, "normalTexture":{"index":3}},
            {"pbrMetallicRoughness": {"baseColorTexture":{"index":0,"texCoord":1}, "metallicRoughnessTexture":{"index":2}}},
            {"pbrMetallicRoughness": {"baseColorTexture":{"index":3}, "metallicRoughnessTexture":{"index":2}}},
        ]
    });
    let before = doc.clone();
    let report = generate(&mut doc, &f.0, 1.0).unwrap();
    assert!(report.contains("0 normal integrations, 3 luminance band-pass, 2 skipped"));
    assert!(report.contains("luminance fallback for material 2"));
    assert_eq!(doc["materials"][3], before["materials"][3]);
    assert_eq!(doc["materials"][4], before["materials"][4]);
    let texture =
        |i: usize| &doc["materials"][i]["pbrMetallicRoughness"]["metallicRoughnessTexture"];
    assert_eq!(texture(0), texture(1));
    assert_ne!(texture(0), texture(2));
    assert_eq!(
        doc["materials"][0]["occlusionTexture"]["index"],
        texture(0)["index"]
    );
    assert_eq!(doc["materials"][0]["occlusionTexture"]["strength"], 0.7);
    for i in 0..3 {
        assert_eq!(doc["materials"][i]["extras"]["c2uHeight"], true);
        let (frame, pixels) = f.orm_pixels(&doc, i);
        assert_eq!(
            (frame.width, frame.height, frame.color_type),
            (16, 16, png::ColorType::Rgba)
        );
        assert!(
            pixels
                .chunks_exact(4)
                .all(|pixel| pixel[..3] == [13, 87, 211])
        );
        assert!(pixels[4 * (8 * 16 + 8) + 3] > pixels[3]);
    }
    assert_eq!(
        read_png(&f.0.join("orm.png"), true).unwrap().1,
        [13, 87, 211, 47]
    );
}

#[test]
fn synthesizes_orm_at_matching_transforms_and_keeps_factors_and_independent_ao() {
    let f = Fixture::new();
    f.png(
        "base.png",
        16,
        16,
        png::ColorType::Grayscale,
        &pattern(false),
    );
    f.png("ao.png", 1, 1, png::ColorType::Grayscale, &[67]);
    let transform = json!({"KHR_texture_transform":{"texCoord":2,"scale":[3,3]}});
    let mut doc = json!({
        "images":[{"uri":"base.png"},{"uri":"ao.png"}],
        "samplers":[{"wrapS":33071}],
        "textures":[{"source":0,"sampler":0},{"source":1,"sampler":0}],
        "materials":[
            {"pbrMetallicRoughness":{"baseColorTexture":{"index":0,"extensions":transform}, "metallicFactor":0.2,"roughnessFactor":0.7},
             "occlusionTexture":{"index":1,"texCoord":2,"extensions":{"KHR_texture_transform":{"scale":[3,3]}}}},
            {"pbrMetallicRoughness":{"baseColorTexture":{"index":0,"texCoord":1}}},
        ]
    });
    let before = doc.clone();
    generate(&mut doc, &f.0, 0.0).unwrap();
    assert_eq!(doc, before);
    generate(&mut doc, &f.0, 1.0).unwrap();
    assert_eq!(
        doc["materials"][0]["occlusionTexture"],
        before["materials"][0]["occlusionTexture"]
    );
    let second = &doc["materials"][1]["pbrMetallicRoughness"]["metallicRoughnessTexture"];
    assert_eq!(second["texCoord"], 1);
    assert_eq!(
        second["index"],
        doc["materials"][0]["pbrMetallicRoughness"]["metallicRoughnessTexture"]["index"]
    );
    let pbr = &doc["materials"][0]["pbrMetallicRoughness"];
    assert_eq!(pbr["metallicFactor"], 0.2);
    assert_eq!(pbr["roughnessFactor"], 0.7);
    let texture = &pbr["metallicRoughnessTexture"];
    assert_eq!(texture["extensions"], transform);
    assert_eq!(
        doc["textures"][texture_index(texture).unwrap()]["sampler"],
        0
    );
    for i in 0..2 {
        assert_eq!(doc["materials"][i]["extras"]["c2uHeight"], true);
        assert!(
            f.orm_pixels(&doc, i)
                .1
                .chunks_exact(4)
                .all(|pixel| pixel[..3] == [255, 255, 255])
        );
    }
}

#[test]
fn integrates_native_normals_and_resamples_height_to_nonconstant_orm() {
    let f = Fixture::new();
    let size = 16;
    let encode = |v: f32| (127.5 + v * 127.5).round() as u8;
    let normals: Vec<_> = (0..size)
        .flat_map(|_| {
            (0..size).flat_map(|x| {
                let slope = -0.7 * (std::f32::consts::TAU * (x as f32 + 0.5) / size as f32).sin();
                let z = (1.0 + slope * slope).sqrt().recip();
                [encode(-slope * z), 128, encode(z)]
            })
        })
        .collect();
    f.png("native.png", size, size, png::ColorType::Rgb, &normals);
    let source_rgb: Vec<_> = (0..8).flat_map(|x| [x, 128 + x, 255 - x]).collect();
    f.png("orm.png", 8, 1, png::ColorType::Rgb, &source_rgb);
    let mut doc = json!({
        "images":[{"uri":"native.png"},{"uri":"orm.png"}],
        "textures":[{"source":0},{"source":1}],
        "materials":[{"normalTexture":{"index":0}, "pbrMetallicRoughness":{"metallicRoughnessTexture":{"index":1}}}]
    });
    assert!(
        generate(&mut doc, &f.0, 1.0)
            .unwrap()
            .contains("1 normal integrations")
    );
    let (frame, pixels) = f.orm_pixels(&doc, 0);
    assert_eq!((frame.width, frame.height), (8, 1));
    for (pixel, rgb) in pixels.chunks_exact(4).zip(source_rgb.chunks_exact(3)) {
        assert_eq!(&pixel[..3], rgb);
    }
    assert!(pixels[3] > 180 && pixels[4 * 3 + 3] < 75 && pixels[4 * 7 + 3] > 180);
}
