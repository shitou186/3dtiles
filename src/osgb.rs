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
) -> Result<(), Box<dyn Error>> {
    use std::fs::File;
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
            let mut root_box = vec![0f64; 6];
            let mut json_buf = vec![];
            let mut json_len = 0i32;
            let in_ptr = str_to_vec_c(&info.in_dir);
            let out_ptr = str_to_vec_c(&info.out_dir);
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
            };
            info.sender.send(t).unwrap();
        })
        .count();

    // merge and root
    let mut tile_array = vec![];
    let mut first_conversion_error = None;
    for _ in 0..task_count {
        let t = receiver
            .recv()
            .map_err(|error| format!("OSGB worker result channel closed unexpectedly: {error}"))?;
        if first_conversion_error.is_none() {
            first_conversion_error = t.error.clone();
        }
        if t.error.is_none() && !t.json.is_empty() {
            tile_array.push(t);
        }
    }
    if let Some(message) = first_conversion_error {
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
    let mut root_json = json!(
        {
            "asset": {
                "version": "1.0",
                "gltfUpAxis": "Z"
            },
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
        let sub_tile = json!({
            "asset": {
                "version": "1.0",
                "gltfUpAxis":"Z"
            },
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
    use super::osgb_batch_convert;
    use std::fs;
    use std::time::{SystemTime, UNIX_EPOCH};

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
            false, false, false, true, skip_missing, 1.5,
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
