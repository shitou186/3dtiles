extern crate libc;
extern crate rayon;
extern crate serde;
extern crate serde_json;

use std::fs;

use rayon::prelude::*;

use std::error::Error;
use std::path::Path;

use crate::common::str_to_vec_c;
use crate::osgb_utils::{
    decode_json_bytes, path_to_utf8, relative_tileset_uri, validate_error_scale,
};

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
struct CompressionStats {
    // Field order is part of the FFI contract with CompressionStatsC.
    baseline_b3dm_bytes: u64,
    final_b3dm_bytes: u64,
    peak_candidate_bytes: u64,
    tiles_total: u64,
    tiles_optimized: u64,
    tiles_baseline_fallback: u64,
    primitives_total: u64,
    topologies_converted: u64,
    simplify_attempted: u64,
    simplify_adopted: u64,
    draco_attempted: u64,
    draco_adopted: u64,
    draco_unsupported: u64,
    draco_invalid: u64,
    draco_encode_failed: u64,
    draco_no_size_benefit: u64,
    jpeg_count: u64,
    jpeg_bytes: u64,
    png_count: u64,
    png_bytes: u64,
    ktx2_count: u64,
    ktx2_bytes: u64,
    estimated_standard_texture_bytes: u64,
    estimated_selected_texture_bytes: u64,
}

impl CompressionStats {
    fn merge_from(&mut self, other: Self) {
        macro_rules! merge {
            ($field:ident) => {
                self.$field = self.$field.saturating_add(other.$field);
            };
        }
        merge!(baseline_b3dm_bytes);
        merge!(final_b3dm_bytes);
        self.peak_candidate_bytes =
            self.peak_candidate_bytes.max(other.peak_candidate_bytes);
        merge!(tiles_total);
        merge!(tiles_optimized);
        merge!(tiles_baseline_fallback);
        merge!(primitives_total);
        merge!(topologies_converted);
        merge!(simplify_attempted);
        merge!(simplify_adopted);
        merge!(draco_attempted);
        merge!(draco_adopted);
        merge!(draco_unsupported);
        merge!(draco_invalid);
        merge!(draco_encode_failed);
        merge!(draco_no_size_benefit);
        merge!(jpeg_count);
        merge!(jpeg_bytes);
        merge!(png_count);
        merge!(png_bytes);
        merge!(ktx2_count);
        merge!(ktx2_bytes);
        merge!(estimated_standard_texture_bytes);
        merge!(estimated_selected_texture_bytes);
    }
}
#[derive(Debug, Default)]
struct CompressionStatsAccumulator {
    stats: CompressionStats,
    first_error: Option<String>,
}

impl CompressionStatsAccumulator {
    fn observe(&mut self, stats: CompressionStats, error: &Option<String>) {
        // Receiver-thread ownership makes this merge deterministic and avoids
        // atomics. Error workers still contribute the partial C++ stats that
        // the RAII FFI guard exported before returning null.
        self.stats.merge_from(stats);
        if self.first_error.is_none() {
            self.first_error = error.clone();
        }
    }
}

fn log_compression_summary(stats: &CompressionStats, elapsed: std::time::Duration) {
    let saved_bytes = stats
        .baseline_b3dm_bytes
        .saturating_sub(stats.final_b3dm_bytes);
    let saved_percent = if stats.baseline_b3dm_bytes == 0 {
        0.0
    } else {
        saved_bytes as f64 * 100.0 / stats.baseline_b3dm_bytes as f64
    };
    info!(
        "OSGB compression summary: baseline={} bytes, final={} bytes, saved={} bytes ({:.2}%); tiles total={}, optimized={}, baseline_fallback={}; primitives={}, topologies_converted={}; simplify attempted={}, adopted={}; Draco attempted={}, adopted={}, unsupported={}, invalid={}, encode_failed={}, no_size_benefit={}; textures JPEG={} ({} bytes), PNG={} ({} bytes), KTX2={} ({} bytes); peak baseline+optimized complete candidates={} bytes; estimated texture memory standard={} bytes, selected={} bytes; elapsed={:.3}s",
        stats.baseline_b3dm_bytes,
        stats.final_b3dm_bytes,
        saved_bytes,
        saved_percent,
        stats.tiles_total,
        stats.tiles_optimized,
        stats.tiles_baseline_fallback,
        stats.primitives_total,
        stats.topologies_converted,
        stats.simplify_attempted,
        stats.simplify_adopted,
        stats.draco_attempted,
        stats.draco_adopted,
        stats.draco_unsupported,
        stats.draco_invalid,
        stats.draco_encode_failed,
        stats.draco_no_size_benefit,
        stats.jpeg_count,
        stats.jpeg_bytes,
        stats.png_count,
        stats.png_bytes,
        stats.ktx2_count,
        stats.ktx2_bytes,
        stats.peak_candidate_bytes,
        stats.estimated_standard_texture_bytes,
        stats.estimated_selected_texture_bytes,
        elapsed.as_secs_f64(),
    );
}

extern "C" {

    fn osgb23dtile_path(
        in_path: *const u8,
        out_path: *const u8,
        box_ptr: *mut f64,
        len: *mut i32,
        x: f64,
        y: f64,
        max_lvl: i32,
        enable_texture_compress: bool,
        enable_meshopt: bool,
        enable_draco: bool,
        enable_unlit: bool,
        skip_missing: bool,
        error_scale: f64,
        stats: *mut CompressionStats,
        tiles_version: *const u8,
    ) -> *mut libc::c_void;

    pub fn osgb2glb(name_in: *const u8, name_out: *const u8) -> bool;

	fn transform_c(radian_x: f64, radian_y: f64, height_min: f64, ptr: *mut f64);

	fn transform_c_with_enu_offset(center_x: f64, center_y: f64, height_min: f64,
	                               enu_offset_x: f64, enu_offset_y: f64, enu_offset_z: f64,
	                               ptr: *mut f64);

    pub fn epsg_convert(insrs: i32, val: *mut f64, gdal: *const libc::c_char, proj: *const libc::c_char) -> bool;

    pub fn enu_init(lon: f64, lat: f64, origin_enu: *mut f64, gdal: *const libc::c_char, proj: *const libc::c_char) -> bool;

    pub fn wkt_convert(gdal: *const libc::c_char, val: *mut f64, gdal: *const libc::c_char) -> bool;

    fn degree2rad(val: f64) -> f64;

    #[allow(dead_code)]
    fn meter_to_lati(m: f64) -> f64;

    #[allow(dead_code)]
    fn meter_to_longti(m: f64, lati: f64) -> f64;

    pub fn get_geo_origin_height() -> f64;

}

#[derive(Debug)]
struct TileResult {
    json: String,
    path: String,
    box_v: Vec<f64>,
    stats: CompressionStats,
    error: Option<String>,
}

struct OsgbInfo {
    in_dir: String,
    out_dir: String,
    sender: ::std::sync::mpsc::Sender<TileResult>,
}

pub fn osgb_batch_convert(
    dir: &Path,
    dir_dest: &Path,
    max_lvl: Option<i32>,
    center_x: f64,
    center_y: f64,
    region_offset: Option<f64>,
    enu_offset: Option<(f64, f64, f64)>,
    origin_height: Option<f64>,
    enable_texture_compress: bool,
    enable_meshopt: bool,
    enable_draco_compress: bool,
    enable_unlit: bool,
    skip_missing: bool,
    error_scale: f64,
    tiles_version: &str,
) -> Result<(), Box<dyn Error>> {
    use std::fs::File;
    let batch_started = std::time::Instant::now();
    use std::io::prelude::*;
    use std::sync::mpsc::channel;

    validate_error_scale(error_scale)?;

    let path = dir.join("Data");
    if !path.exists() || !path.is_dir() {
        return Err(From::from(format!("dir {} not exist", path.display())));
    }

    let (sender, receiver) = channel();
    let mut osgb_dir_pair: Vec<OsgbInfo> = vec![];
    let mut task_count = 0;
    fs::create_dir_all(dir_dest)?;
    for entry in fs::read_dir(&path)? {
        let entry = entry?;
        let path_tile = entry.path();
        if path_tile.is_dir() {
            // if Tile_xx_xx.osgb
            let stem = path_tile
                .file_stem()
                .and_then(|value| value.to_str())
                .ok_or_else(|| {
                    format!(
                        "OSGB tile directory has no valid UTF-8 file stem: {}",
                        path_tile.display()
                    )
                })?;
            let osgb = path_tile.join(stem).with_extension("osgb");
            match fs::metadata(&osgb) {
                Ok(metadata) if metadata.is_file() => {
                    task_count += 1;
                    let out_dir = dir_dest.join("Data").join(stem);
                    fs::create_dir_all(&out_dir)?;
                    osgb_dir_pair.push(OsgbInfo {
                        in_dir: path_to_utf8(&osgb, "OSGB input path")?.to_owned(),
                        out_dir: path_to_utf8(&out_dir, "OSGB output path")?.to_owned(),
                        sender: sender.clone(),
                    });
                }
                Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                    if skip_missing {
                        warn!("skipping missing top-level OSGB file: {}", osgb.display());
                    } else {
                        return Err(format!(
                            "required top-level OSGB file is missing: {}",
                            osgb.display()
                        )
                        .into());
                    }
                }
                Ok(_) => {
                    return Err(format!(
                        "top-level OSGB path is not a regular file: {}",
                        osgb.display()
                    )
                    .into());
                }
                Err(error) => {
                    return Err(format!(
                        "failed to inspect top-level OSGB file {}: {error}",
                        osgb.display()
                    )
                    .into());
                }
            }
        }
    }

    let rad_x = unsafe { degree2rad(center_x) };
    let rad_y = unsafe { degree2rad(center_y) };

    let max_lvl: i32 = max_lvl.unwrap_or(100);
    osgb_dir_pair
        .into_par_iter()
        .map(|info| unsafe {
            let mut stats = CompressionStats::default();
            let mut root_box = vec![0f64; 6];
            let mut json_buf = vec![];
            let mut json_len = 0i32;
            let in_ptr = str_to_vec_c(&info.in_dir);
            let out_ptr = str_to_vec_c(&info.out_dir);
            let version_ptr = str_to_vec_c(tiles_version);
            let out_ptr = osgb23dtile_path(
                in_ptr.as_ptr(),
                out_ptr.as_ptr(),
                root_box.as_mut_ptr(),
                (&mut json_len) as *mut i32,
                rad_x,
                rad_y,
                max_lvl,
                enable_texture_compress,
                enable_meshopt,
                enable_draco_compress,
                enable_unlit,
                skip_missing,
                error_scale,
                (&mut stats) as *mut CompressionStats,
                version_ptr.as_ptr(),
            );
            let (json, conversion_error) = if out_ptr.is_null() {
                let message = format!("failed: {}", info.in_dir);
                error!("{}", message);
                (String::new(), Some(message))
            } else if json_len <= 0 {
                // A non-null allocation with a non-positive length is an invalid
                // FFI result. Free it before reporting the contract violation.
                libc::free(out_ptr);
                (
                    String::new(),
                    Some(format!(
                        "C++ returned invalid tileset JSON length {} for {}",
                        json_len, info.in_dir
                    )),
                )
            } else {
                json_buf.resize(json_len as usize, 0);
                libc::memcpy(
                    json_buf.as_mut_ptr() as *mut libc::c_void,
                    out_ptr,
                    json_len as usize,
                );
                libc::free(out_ptr);
                match decode_json_bytes(json_buf, &info.in_dir) {
                    Ok(json) => (json, None),
                    Err(message) => (String::new(), Some(message)),
                }
            };
            let t = TileResult {
                path: info.out_dir.into(),
                json,
                box_v: root_box,
                error: conversion_error,
                stats,
            };
            info.sender.send(t).unwrap();
        })
        .count();

    // merge and root
    let mut tile_array = vec![];
    let mut stats_accumulator = CompressionStatsAccumulator::default();
    for _ in 0..task_count {
        let t = receiver
            .recv()
            .map_err(|error| format!("OSGB worker result channel closed unexpectedly: {error}"))?;
        // Production uses the same accumulator seam as the focused test. Both
        // successful and failed workers are observed before the outer error
        // policy decides whether tileset assembly may continue.
        stats_accumulator.observe(t.stats, &t.error);
        if t.error.is_none() && !t.json.is_empty() {
            tile_array.push(t);
        }
    }
    log_compression_summary(&stats_accumulator.stats, batch_started.elapsed());
    if let Some(message) = stats_accumulator.first_error {
        return Err(message.into());
    }
    if tile_array.is_empty() {
        return Err("no OSGB tiles were converted".into());
    }
    // Rayon workers finish in nondeterministic order. Sorting makes the root
    // children array and resulting tileset.json reproducible across runs.
    tile_array.sort_by(|left, right| left.path.cmp(&right.path));

    let mut root_box = vec![-1.0E+38f64, -1.0E+38, -1.0E+38, 1.0E+38, 1.0E+38, 1.0E+38];
    let mut root_geometric_error = 0.0;
    for x in tile_array.iter() {
        for i in 0..3 {
            if x.box_v[i] > root_box[i] {
                root_box[i] = x.box_v[i]
            }
        }
        for i in 3..6 {
            if x.box_v[i] < root_box[i] {
                root_box[i] = x.box_v[i]
            }
        }
        let json_val: serde_json::Value = serde_json::from_str(&x.json).map_err(|error| {
            format!("invalid tileset JSON returned for {}: {error}", x.path)
        })?;
        let ge = json_val["geometricError"].as_f64().ok_or_else(|| {
            format!("tileset JSON for {} has no numeric geometricError", x.path)
        })?;
        if ge > root_geometric_error {
            root_geometric_error = ge;
        }
    }

    //let root_geometric_error = get_geometric_error(center_y, 10);
    // Use origin height: priority: origin_height > enu_offset.2 > region_offset calculation
    let tras_height = if let Some(h) = origin_height {
        h
    } else if let Some((_, _, enu_z)) = enu_offset {
        enu_z
    } else if let Some(v) = region_offset {
        v - root_box[5]
    } else {
        0f64
    };
    let mut trans_vec = vec![0f64; 16];
    unsafe {
        if let Some((enu_x, enu_y, enu_z)) = enu_offset {
            // Use the ENU-aware transform function
            transform_c_with_enu_offset(center_x, center_y, tras_height, enu_x, enu_y, enu_z, trans_vec.as_mut_ptr());
        } else {
            // Use standard transform function
            transform_c(center_x, center_y, tras_height, trans_vec.as_mut_ptr());
        }
    }
    let is_gltf = tiles_version == "1.1";
    let mut asset = json!({ "version": tiles_version });
    if !is_gltf {
        asset["gltfUpAxis"] = json!("Z");
    }
    let mut root_json = json!(
        {
            "asset": asset,
            "geometricError": root_geometric_error,
            "root" : {
                "transform" : trans_vec,
                "boundingVolume" : {
                    "box": box_to_tileset_box(&root_box)
                },
                "geometricError": root_geometric_error,
                "refine": "REPLACE",
                "children": []
            }
        }
    );

    for x in tile_array {
        let path = x.path;
        let json_val: serde_json::Value = serde_json::from_str(&x.json).map_err(|error| {
            format!("invalid tileset JSON returned for {path}: {error}")
        })?;
        let tile_box = json_val["boundingVolume"]["box"]
            .as_array()
            .ok_or_else(|| format!("tileset JSON for {path} has no boundingVolume.box"))?;
        let tile_geometric_error = json_val["geometricError"]
            .as_f64()
            .ok_or_else(|| format!("tileset JSON for {path} has no numeric geometricError"))?;
        let tile_uri = relative_tileset_uri(Path::new(&path), dir_dest)?;
        let tile_object = json!(
            {
                "boundingVolume": {
                    "box": &tile_box
                },
                "geometricError": tile_geometric_error,
                "content": {
                    "uri" : tile_uri
                }
            }
        );
        root_json["root"]["children"]
            .as_array_mut()
            .ok_or("internal root tileset children field is not an array")?
            .push(tile_object);
        let mut sub_asset = json!({ "version": tiles_version });
        if !is_gltf {
            sub_asset["gltfUpAxis"] = json!("Z");
        }
        let sub_tile = json!({
            "asset": sub_asset,
            "geometricError": tile_geometric_error,
            "root": json_val
        }
        );
        let out_file = Path::new(&path).join("tileset.json");
        let mut f = File::create(out_file)?;
        f.write_all(serde_json::to_string_pretty(&sub_tile)?.as_bytes())?;
    }
    let path_json = dir_dest.join("tileset.json");
    let mut f = File::create(path_json)?;
    f.write_all(serde_json::to_string_pretty(&root_json)?.as_bytes())?;
    Ok(())
}

#[allow(dead_code)]
fn get_geometric_error(center_y: f64, lvl: i32) -> f64 {
    use std::f64;
    let x = center_y * f64::consts::PI / 180.0;
    let round = x.cos() * 2.0 * f64::consts::PI * 6378137.0;
    let pow = 2i32.pow(lvl as u32 - 2);
    4.0 * round / (256 * pow) as f64
}

fn box_to_tileset_box(box_v: &Vec<f64>) -> Vec<f64> {
    let mut box_new = vec![];
    box_new.push((box_v[0] + box_v[3]) / 2.0);
    box_new.push((box_v[1] + box_v[4]) / 2.0);
    box_new.push((box_v[2] + box_v[5]) / 2.0);

    box_new.push((box_v[3] - box_v[0]).abs() / 2.0);
    box_new.push(0.0);
    box_new.push(0.0);

    box_new.push(0.0);
    box_new.push((box_v[4] - box_v[1]).abs() / 2.0);
    box_new.push(0.0);

    box_new.push(0.0);
    box_new.push(0.0);
    box_new.push((box_v[5] - box_v[2]).abs() / 2.0);

    box_new
}

#[cfg(test)]
mod tests {
    use super::{
        osgb_batch_convert, CompressionStats, CompressionStatsAccumulator,
    };
    use std::fs;
    use std::time::{SystemTime, UNIX_EPOCH};

    #[test]
    fn compression_stats_layout_and_merge_are_stable() {
        assert_eq!(
            std::mem::size_of::<CompressionStats>(),
            24 * std::mem::size_of::<u64>()
        );
        macro_rules! assert_offset {
            ($field:ident, $ordinal:expr) => {
                assert_eq!(
                    std::mem::offset_of!(CompressionStats, $field),
                    $ordinal * std::mem::size_of::<u64>()
                );
            };
        }
        assert_offset!(baseline_b3dm_bytes, 0);
        assert_offset!(final_b3dm_bytes, 1);
        assert_offset!(peak_candidate_bytes, 2);
        assert_offset!(tiles_total, 3);
        assert_offset!(tiles_optimized, 4);
        assert_offset!(tiles_baseline_fallback, 5);
        assert_offset!(primitives_total, 6);
        assert_offset!(topologies_converted, 7);
        assert_offset!(simplify_attempted, 8);
        assert_offset!(simplify_adopted, 9);
        assert_offset!(draco_attempted, 10);
        assert_offset!(draco_adopted, 11);
        assert_offset!(draco_unsupported, 12);
        assert_offset!(draco_invalid, 13);
        assert_offset!(draco_encode_failed, 14);
        assert_offset!(draco_no_size_benefit, 15);
        assert_offset!(jpeg_count, 16);
        assert_offset!(jpeg_bytes, 17);
        assert_offset!(png_count, 18);
        assert_offset!(png_bytes, 19);
        assert_offset!(ktx2_count, 20);
        assert_offset!(ktx2_bytes, 21);
        assert_offset!(estimated_standard_texture_bytes, 22);
        assert_offset!(estimated_selected_texture_bytes, 23);

        let mut total = CompressionStats::default();
        let mut first = CompressionStats::default();
        let mut second = CompressionStats::default();
        macro_rules! set_stat {
            ($field:ident, $ordinal:expr) => {
                first.$field = $ordinal;
                second.$field = $ordinal * 10;
            };
        }
        set_stat!(baseline_b3dm_bytes, 1);
        set_stat!(final_b3dm_bytes, 2);
        first.peak_candidate_bytes = 1_000;
        second.peak_candidate_bytes = 900;
        set_stat!(tiles_total, 4);
        set_stat!(tiles_optimized, 5);
        set_stat!(tiles_baseline_fallback, 6);
        set_stat!(primitives_total, 7);
        set_stat!(topologies_converted, 8);
        set_stat!(simplify_attempted, 9);
        set_stat!(simplify_adopted, 10);
        set_stat!(draco_attempted, 11);
        set_stat!(draco_adopted, 12);
        set_stat!(draco_unsupported, 13);
        set_stat!(draco_invalid, 14);
        set_stat!(draco_encode_failed, 15);
        set_stat!(draco_no_size_benefit, 16);
        set_stat!(jpeg_count, 17);
        set_stat!(jpeg_bytes, 18);
        set_stat!(png_count, 19);
        set_stat!(png_bytes, 20);
        set_stat!(ktx2_count, 21);
        set_stat!(ktx2_bytes, 22);
        set_stat!(estimated_standard_texture_bytes, 23);
        set_stat!(estimated_selected_texture_bytes, 24);

        total.merge_from(first);
        total.merge_from(second);
        macro_rules! assert_sum {
            ($field:ident, $ordinal:expr) => {
                assert_eq!(total.$field, $ordinal * 11);
            };
        }
        assert_sum!(baseline_b3dm_bytes, 1);
        assert_sum!(final_b3dm_bytes, 2);
        assert_eq!(total.peak_candidate_bytes, 1_000);
        assert_sum!(tiles_total, 4);
        assert_sum!(tiles_optimized, 5);
        assert_sum!(tiles_baseline_fallback, 6);
        assert_sum!(primitives_total, 7);
        assert_sum!(topologies_converted, 8);
        assert_sum!(simplify_attempted, 9);
        assert_sum!(simplify_adopted, 10);
        assert_sum!(draco_attempted, 11);
        assert_sum!(draco_adopted, 12);
        assert_sum!(draco_unsupported, 13);
        assert_sum!(draco_invalid, 14);
        assert_sum!(draco_encode_failed, 15);
        assert_sum!(draco_no_size_benefit, 16);
        assert_sum!(jpeg_count, 17);
        assert_sum!(jpeg_bytes, 18);
        assert_sum!(png_count, 19);
        assert_sum!(png_bytes, 20);
        assert_sum!(ktx2_count, 21);
        assert_sum!(ktx2_bytes, 22);
        assert_sum!(estimated_standard_texture_bytes, 23);
        assert_sum!(estimated_selected_texture_bytes, 24);

        let mut saturated = CompressionStats {
            baseline_b3dm_bytes: u64::MAX - 1,
            ..CompressionStats::default()
        };
        saturated.merge_from(CompressionStats {
            baseline_b3dm_bytes: 2,
            ..CompressionStats::default()
        });
        assert_eq!(saturated.baseline_b3dm_bytes, u64::MAX);
    }

    #[test]
    fn compression_stats_accumulator_merges_all_workers_and_keeps_first_error() {
        let mut accumulator = CompressionStatsAccumulator::default();
        accumulator.observe(
            CompressionStats {
                tiles_total: 1,
                baseline_b3dm_bytes: 100,
                ..CompressionStats::default()
            },
            &None,
        );
        accumulator.observe(
            CompressionStats {
                tiles_total: 2,
                final_b3dm_bytes: 60,
                ..CompressionStats::default()
            },
            &Some("first worker error".to_string()),
        );
        accumulator.observe(
            CompressionStats {
                tiles_total: 4,
                peak_candidate_bytes: 900,
                ..CompressionStats::default()
            },
            &Some("later worker error".to_string()),
        );

        assert_eq!(accumulator.stats.tiles_total, 7);
        assert_eq!(accumulator.stats.baseline_b3dm_bytes, 100);
        assert_eq!(accumulator.stats.final_b3dm_bytes, 60);
        assert_eq!(accumulator.stats.peak_candidate_bytes, 900);
        assert_eq!(
            accumulator.first_error.as_deref(),
            Some("first worker error")
        );
    }
    fn missing_top_level_fixture() -> (std::path::PathBuf, std::path::PathBuf) {
        let unique = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let root = std::env::temp_dir().join(format!(
            "3dtiles-missing-top-level-{}-{unique}",
            std::process::id()
        ));
        fs::create_dir_all(root.join("Data/Tile_0")).unwrap();
        let output = root.join("output");
        (root, output)
    }

    fn run_missing_fixture(
        input: &std::path::Path,
        output: &std::path::Path,
        skip_missing: bool,
    ) -> Result<(), Box<dyn std::error::Error>> {
        osgb_batch_convert(
            input, output, None, 0.0, 0.0, None, None, None,
            false, false, false, true, skip_missing, 1.5, "1.0",
        )
    }

    #[test]
    fn strict_mode_rejects_missing_top_level_osgb() {
        let (input, output) = missing_top_level_fixture();
        let error = run_missing_fixture(&input, &output, false).unwrap_err();
        assert!(error.to_string().contains("required top-level OSGB file is missing"));
        fs::remove_dir_all(input).unwrap();
    }

    #[test]
    fn skip_missing_omits_top_level_file_but_rejects_empty_batch() {
        let (input, output) = missing_top_level_fixture();
        let error = run_missing_fixture(&input, &output, true).unwrap_err();
        assert!(error.to_string().contains("no OSGB tiles were converted"));
        fs::remove_dir_all(input).unwrap();
    }
}
