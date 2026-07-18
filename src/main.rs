extern crate clap;
extern crate serde;
#[macro_use]
extern crate serde_json;
extern crate serde_xml_rs;
#[macro_use]
extern crate log;
extern crate byteorder;
extern crate chrono;
extern crate env_logger;
extern crate libc;

mod common;
mod fbx;
pub mod fun_c;
mod osgb;
mod osgb_utils;
mod shape;

use chrono::prelude::*;
use clap::{Arg, ArgAction, ArgMatches, Command};
use log::LevelFilter;
use serde::Deserialize;
use std::io::Write;

/// Setup OpenSceneGraph environment variables for plugin loading
fn setup_osg_environment() {
    use std::env;

    // Get the executable directory
    let exe_path = env::current_exe().ok();
    let exe_dir = exe_path.as_ref().and_then(|p| p.parent());

    // Try to set OSG_LIBRARY_PATH if not already set
    if env::var("OSG_LIBRARY_PATH").is_err() {
        if let Some(dir) = exe_dir {
            // Check for osgPlugins directory next to the executable
            let plugins_dir = dir.join("osgPlugins-3.6.5");
            if plugins_dir.exists() {
                unsafe { env::set_var("OSG_LIBRARY_PATH", &plugins_dir) };
                info!("OSG_LIBRARY_PATH set to: {:?}", plugins_dir);
            } else {
                // Fallback: try to find plugins in common locations
                let alt_plugins = dir.join("lib").join("osgPlugins-3.6.5");
                if alt_plugins.exists() {
                    unsafe { env::set_var("OSG_LIBRARY_PATH", &alt_plugins) };
                    info!("OSG_LIBRARY_PATH set to: {:?}", alt_plugins);
                }
            }
        }
    }

    // Setup GDAL_DATA and PROJ_DATA paths
    if env::var("GDAL_DATA").is_err() {
        if let Some(dir) = exe_dir {
            let gdal_data = dir.join("gdal");
            if gdal_data.exists() {
                unsafe { env::set_var("GDAL_DATA", &gdal_data) };
            }
        }
    }

    if env::var("PROJ_DATA").is_err() {
        if let Some(dir) = exe_dir {
            let proj_data = dir.join("proj");
            if proj_data.exists() {
                unsafe { env::set_var("PROJ_DATA", &proj_data) };
            }
        }
    }
}

/// Parse and validate `--error-scale` before any filesystem or conversion work
/// starts. The same domain rule is also enforced at the Rust/C++ boundary for
/// values coming from the JSON config, which is an independent input source.
fn parse_error_scale(value: &str) -> Result<f64, String> {
    let parsed = value
        .parse::<f64>()
        .map_err(|_| format!("error-scale must be a number, got {value}"))?;
    osgb_utils::validate_error_scale(parsed)?;
    Ok(parsed)
}

/// Resolve the effective value without assigning a Clap default. Keeping the
/// CLI value optional is intentional: a parser-level default would look like
/// an explicit CLI value and incorrectly prevent the JSON config from winning.
fn resolve_error_scale(
    cli_value: Option<f64>,
    config: &serde_json::Value,
) -> Result<f64, String> {
    // Validate the config's type even when an explicit CLI value wins. A
    // malformed config must never be accepted merely because it is overridden.
    let config_value = config
        .get("error_scale")
        .map(|value| {
            value
                .as_f64()
                .ok_or_else(|| "error_scale must be a number".to_string())
        })
        .transpose()?;
    let value = cli_value.or(config_value).unwrap_or(1.5);
    osgb_utils::validate_error_scale(value)?;
    Ok(value)
}

fn parse_osgb_config(config: &str) -> Result<serde_json::Value, String> {
    if config.is_empty() {
        return Ok(serde_json::Value::Null);
    }
    serde_json::from_str(config)
        .map_err(|error| format!("invalid OSGB config JSON: {error}"))
}

fn resolve_existing_input(input: &str) -> Result<String, String> {
    let path = std::path::Path::new(input);
    if !path.exists() {
        return Err(format!("{input} does not exist"));
    }
    let absolute = path
        .canonicalize()
        .map_err(|error| format!("failed to canonicalize input {input}: {error}"))?;
    absolute
        .into_os_string()
        .into_string()
        .map_err(|_| format!("input path is not valid UTF-8: {input}"))
}

/// Keep OSGB-only arguments in one command fragment so their parser behavior
/// can be tested without starting the native OSG/GDAL conversion pipeline.
fn add_osgb_options(command: Command) -> Command {
    command
        .arg(
            Arg::new("skip-missing")
                .long("skip-missing")
                .help("Skip missing PagedLOD child files instead of failing (OSGB only)")
                .action(ArgAction::SetTrue),
        )
        .arg(
            Arg::new("error-scale")
                .long("error-scale")
                .help("Set the parent geometric-error scale (OSGB only; config/default: 1.5)")
                .value_parser(parse_error_scale)
                .num_args(1),
        )
}

/// Reject options that would otherwise be silently ignored by non-OSGB
/// converters. Returning a CLI error is safer than logging a misleading
/// "enabled" message for an option that has no effect.
fn validate_osgb_options(matches: &ArgMatches) -> Result<(), String> {
    let format = matches
        .get_one::<String>("format")
        .expect("format is required");
    if format == "osgb" {
        return Ok(());
    }

    let mut invalid_options = Vec::new();
    if matches.get_flag("skip-missing") {
        invalid_options.push("--skip-missing");
    }
    if matches.get_one::<f64>("error-scale").is_some() {
        invalid_options.push("--error-scale");
    }

    if invalid_options.is_empty() {
        Ok(())
    } else {
        Err(format!(
            "{} is only valid with --format osgb",
            invalid_options.join(" and ")
        ))
    }
}

fn main() {
    use std::env;

    // Setup OSG plugin path for runtime plugin loading
    setup_osg_environment();

    if let Err(_) = env::var("RUST_LOG") {
        unsafe { env::set_var("RUST_LOG", "info") };
    }
    unsafe { env::set_var("RUST_BACKTRACE", "1") };
    let mut builder = env_logger::Builder::from_default_env();
    builder
        .format(|buf, record| {
            let dt = Local::now();
            writeln!(
                buf,
                "{}: {} - {}",
                record.level(),
                dt.format("%Y-%m-%d %H:%M:%S").to_string(),
                record.args()
            )
        })
        .filter(None, LevelFilter::Info)
        .init();
    //env_logger::init();
    let matches = add_osgb_options(Command::new("Make 3dtile program")
        .version("1.0")
        .author("fanvanzh <fanvanzh@sina.com>")
        .about("a very fast 3dtile tool")
        .arg(
            Arg::new("input")
                .short('i')
                .long("input")
                .value_name("FILE")
                .help("Set the input file")
                .required(true)
                .num_args(1),
        )
        .arg(
            Arg::new("output")
                .short('o')
                .long("output")
                .value_name("FILE")
                .help("Set the out file")
                .required(true)
                .num_args(1),
        )
        .arg(
            Arg::new("format")
                .short('f')
                .long("format")
                .value_name("osgb,shape,gltf,b3dm,fbx")
                .help("Set input format")
                .required(true)
                .value_parser(["osgb", "shape", "gltf", "b3dm", "fbx"])
                .num_args(1),
        )
        .arg(
            Arg::new("config")
                .short('c')
                .long("config")
                .help(
                    "Set the tile config:
{
    \"x\": x,
    \"y\": y,
    \"offset\": 0,
    \"max_lvl\" : 20,
    \"pbr\" : false,
    \"error_scale\" : 1.5
}",
                )
                .num_args(1),
        )
        .arg(
            Arg::new("height")
                .long("height")
                .help("Set the shapefile height field")
                .num_args(1),
        )
        .arg(
            Arg::new("verbose")
                .short('v')
                .long("verbose")
                .help("Set output verbose ")
                .action(ArgAction::SetTrue),
        )
        .arg(
            Arg::new("enable-draco")
                .long("enable-draco")
                .help("Enable Draco mesh compression")
                .action(ArgAction::SetTrue),
        )
        .arg(
            Arg::new("enable-simplify")
                .long("enable-simplify")
                .help("Enable triangle-list mesh simplification; unsupported primitive modes are kept unchanged")
                .action(ArgAction::SetTrue),
        )
        .arg(
            Arg::new("enable-texture-compress")
                .long("enable-texture-compress")
                .help("Try KTX2 texture compression; fall back to PNG/JPEG when Basis Universal fails")
                .action(ArgAction::SetTrue),
        )
        .arg(
            Arg::new("enable-lod")
                .long("enable-lod")
                .help("Enable LOD (Level of Detail) with default configuration")
                .action(ArgAction::SetTrue),
        )
        .arg(
            Arg::new("enable-unlit")
                .long("enable-unlit")
                .help("Enable KHR_materials_unlit extension (useful for baked lighting)")
                .action(ArgAction::SetTrue),
        )
        .arg(
           Arg::new("lon")
            .long("lon")
            .help("Set the longitude")
            .num_args(1),
        )
        .arg(
           Arg::new("lat")
            .long("lat")
            .help("Set the latitude")
            .num_args(1),
        )
        .arg(
           Arg::new("alt")
            .long("alt")
            .help("Set the altitude")
            .num_args(1),
        )
        .arg(
           Arg::new("geoid")
            .long("geoid")
            .help("Set the geoid model for height conversion (none, egm84, egm96, egm2008). Converts orthometric height (e.g., China 1985) to ellipsoidal height (WGS84)")
            .value_parser(["none", "egm84", "egm96", "egm2008"])
            .num_args(1),
        )
        .arg(
           Arg::new("geoid-path")
            .long("geoid-path")
            .help("Set the path to geoid data files (egm96-5.pgm, etc.). Default: GEOGRAPHICLIB_GEOID_PATH env or /usr/local/share/GeographicLib/geoids")
            .num_args(1),
        )
        .arg(
            Arg::new("tiles-version")
                .long("tiles-version")
                .help("3D Tiles specification version: 1.0 outputs B3DM, 1.1 outputs GLB")
                .value_parser(["1.0", "1.1"])
                .default_value("1.0")
                .num_args(1),
        )
        )
        .get_matches();

    if let Err(message) = validate_osgb_options(&matches) {
        clap::Error::raw(clap::error::ErrorKind::ArgumentConflict, message).exit();
    }

    let input = matches
        .get_one::<String>("input")
        .expect("input is required")
        .as_str();
    let output = matches
        .get_one::<String>("output")
        .expect("output is required")
        .as_str();
    let format = matches
        .get_one::<String>("format")
        .expect("format is required")
        .as_str();
    let tile_config = matches
        .get_one::<String>("config")
        .map(|s| s.as_str())
        .unwrap_or("");
    let height_field = matches
        .get_one::<String>("height")
        .map(|s| s.as_str())
        .unwrap_or("");

    let lat_val = matches
        .get_one::<String>("lat")
        .and_then(|s| s.parse::<f64>().ok());
    let lon_val = matches
        .get_one::<String>("lon")
        .and_then(|s| s.parse::<f64>().ok());
    let alt_val = matches
        .get_one::<String>("alt")
        .and_then(|s| s.parse::<f64>().ok());
    let geoid_model = matches
        .get_one::<String>("geoid")
        .map(|s| s.as_str())
        .unwrap_or("none");
    let geoid_path = matches
        .get_one::<String>("geoid-path")
        .map(|s| s.as_str())
        .unwrap_or("");
    // Keep this as Option so an explicit CLI value can take precedence over the
    // config file. Validation is repeated at the Rust/C++ boundary because the
    // config file is another independent input source.
    let error_scale = matches.get_one::<f64>("error-scale").copied();

    // Parse feature flags
    let enable_draco = matches.get_flag("enable-draco");
    let enable_simplify = matches.get_flag("enable-simplify");
    let enable_texture_compress = matches.get_flag("enable-texture-compress");
    let enable_lod = matches.get_flag("enable-lod");
    let enable_unlit = matches.get_flag("enable-unlit");
    let skip_missing = matches.get_flag("skip-missing");
    let tiles_version = matches
        .get_one::<String>("tiles-version")
        .map(|s| s.as_str())
        .unwrap_or("1.0");

    if matches.get_flag("verbose") {
        info!("set program versose on");
    }
    if enable_draco {
        info!("Draco compression enabled");
    }
    if enable_simplify {
        info!("Triangle-list mesh simplification enabled");
    }
    if enable_texture_compress {
        info!("KTX2 texture compression requested (PNG/JPEG fallback enabled)");
    }
    if enable_lod {
        info!("LOD (Level of Detail) enabled with default configuration [1.0, 0.5, 0.25]");
    }
    if skip_missing {
        info!("Skip missing PagedLOD files enabled");
    }

    // Initialize geoid calculator if geoid model is specified
    if geoid_model != "none" {
        info!("Initializing geoid model: {} with path: {}", geoid_model, if geoid_path.is_empty() { "default" } else { geoid_path });
        let geoid_path_c = std::ffi::CString::new(geoid_path).unwrap_or_default();
        let geoid_model_c = std::ffi::CString::new(geoid_model).unwrap_or_default();
        let success = unsafe { fun_c::init_geoid(geoid_model_c.as_ptr(), geoid_path_c.as_ptr()) };
        if !success {
            error!("Failed to initialize geoid model: {}. Height conversion will be disabled.", geoid_model);
        }
    }

    // Resolve input through a Result-returning path so command-line dispatch
    // cannot accidentally log a fatal validation error and still exit 0.
    let input_buf = match resolve_existing_input(input) {
        Ok(path) => path,
        Err(message) => {
            error!("{}", message);
            std::process::exit(1);
        }
    };
    let input = input_buf.as_str();

    match format {
        "osgb" => {
            // osgb默认开启material_unlit
            if let Err(message) = convert_osgb(
                input,
                output,
                tile_config,
                enable_simplify,
                enable_texture_compress,
                enable_draco,
                true,
                skip_missing,
                error_scale,
                tiles_version,
            ) {
                error!("{}", message);
                std::process::exit(1);
            }
        }
        "shape" => {
            convert_shapefile(
                input,
                output,
                height_field,
                enable_lod,
                enable_simplify,
                enable_draco,
                tiles_version,
            );
        }
        "gltf" => {
            convert_gltf(input, output);
        }
        "b3dm" => {
            convert_b3dm(input, output);
        }
        "fbx" => {
            convert_fbx_cmd(
                input,
                output,
                tile_config,
                enable_texture_compress,
                enable_simplify,
                enable_draco,
                enable_unlit,
                enable_lod,
                lat_val,
                lon_val,
                alt_val,
                tiles_version,
            );
        }
        _ => {
            error!("not support now.");
        }
    }
}

fn convert_fbx_cmd(
    input: &str,
    output: &str,
    config: &str,
    enable_texture_compress: bool,
    enable_simplify: bool,
    enable_draco: bool,
    enable_unlit: bool,
    enable_lod: bool,
    lat: Option<f64>,
    lon: Option<f64>,
    height: Option<f64>,
    tiles_version: &str,
) {
    use serde_json::Value;

    let mut max_lvl: Option<i32> = None;
    // Default to CLI args, or 0.0
    let mut longitude = lon.unwrap_or(0.0);
    let mut latitude = lat.unwrap_or(0.0);
    let mut height_f = height.unwrap_or(0.0);

    if !config.is_empty() {
        if let Ok(val) = serde_json::from_str::<Value>(config) {
            if let Some(lvl) = val["max_lvl"].as_i64() {
                max_lvl = Some(lvl as i32);
            }
            // Only use config values if CLI args are not provided
            if lon.is_none() {
                if let Some(x) = val["x"].as_f64() {
                    longitude = x;
                }
            }
            if lat.is_none() {
                if let Some(y) = val["y"].as_f64() {
                    latitude = y;
                }
            }
            if height.is_none() {
                if let Some(h) = val["height"].as_f64() {
                    height_f = h;
                } else if let Some(offset) = val["offset"].as_f64() {
                    height_f = offset;
                }
            }
        } else {
            error!("config is not valid json");
        }
    }

    info!("Starting FBX conversion: {} -> {}", input, output);
    info!("Origin: lon={}, lat={}, height={}", longitude, latitude, height_f);
    if enable_lod {
        warn!("LOD is not supported for FBX; flag will be ignored");
    }

    if let Err(e) = fbx::convert_fbx(
        input,
        output,
        max_lvl,
        enable_texture_compress,
        enable_simplify,
        enable_draco,
        enable_unlit,
        longitude,
        latitude,
        height_f,
        tiles_version,
    ) {
        error!("FBX conversion failed: {}", e);
    } else {
        info!("FBX conversion finished successfully.");
    }
}

fn convert_b3dm(src: &str, dest: &str) {
    use std::fs::File;
    use std::io::prelude::*;
    use std::path::Path;

    use byteorder::{LittleEndian, ReadBytesExt};
    use std::io::Cursor;
    //use std::io::SeekFrom;

    if !dest.ends_with(".gltf") && !dest.ends_with(".glb") {
        error!("output format not support now: {}", dest);
        return;
    }
    if !src.ends_with(".b3dm") {
        error!("input format must be b3dm");
    }
    if Path::new(src).exists() && Path::new(src).is_file() {
        if let Ok(mut f) = File::open(src) {
            let mut buffer = Vec::new();
            f.read_to_end(&mut buffer).unwrap();
            let mut rdr = Cursor::new(buffer);
            let offset = {
                rdr.set_position(12);
                let fj_len = rdr.read_u32::<LittleEndian>().unwrap();
                rdr.read_u32::<LittleEndian>().unwrap();
                let bj_len = rdr.read_u32::<LittleEndian>().unwrap();
                let offset = fj_len + bj_len + 28;
                offset as usize
            };
            if let Ok(mut df) = File::create(dest) {
                let buf = rdr.get_ref();
                df.write_all(&buf.as_slice()[offset..]).unwrap();
            }
        }
    }
    info!("task over");
}

// convert any thing to gltf
fn convert_gltf(src: &str, dest: &str) {
    use std::ffi::CString;
    if !dest.ends_with(".gltf") && !dest.ends_with(".glb") {
        error!("output format not support now: {}", dest);
        return;
    }
    if !src.ends_with(".osgb")
        && !src.ends_with(".osg")
        && !src.ends_with(".obj")
        && !src.ends_with(".fbx")
        && !src.ends_with(".3ds")
    {
        error!("input format not support now: {}", src);
        return;
    }
    unsafe {
        let c_str = CString::new(dest).unwrap();
        let ret = osgb::osgb2glb(src.as_ptr(), c_str.as_ptr() as *const u8);
        if !ret {
            error!("convert failed");
        } else {
            info!("task over");
        }
    }
}

#[allow(dead_code)]
#[allow(non_snake_case)]
#[derive(Debug, Deserialize, PartialEq)]
struct ModelMetadata {
    #[serde(rename = "@version")]
    pub version: String,
    pub SRS: String,
    pub SRSOrigin: String,
}

fn convert_osgb(
    src: &str,
    dest: &str,
    config: &str,
    enable_simplify: bool,
    enable_texture_compress: bool,
    enable_draco: bool,
    enable_unlit: bool,
    skip_missing: bool,
    cli_error_scale: Option<f64>,
    tiles_version: &str,
) -> Result<(), String> {
    use std::fs::File;
    use std::io::prelude::*;
    use std::time;

    let dir = std::path::Path::new(src);
    let dir_dest = std::path::Path::new(dest);

    let mut center_x = 0f64;
    let mut center_y = 0f64;
    let mut max_lvl = None;
    let mut trans_region = None;
    let mut enu_offset: Option<(f64, f64, f64)> = None;
    let mut origin_height: Option<f64> = None;

    // try parse metadata.xml
    let metadata_file = dir.join("metadata.xml");
    info!("Looking for metadata.xml at: {:?}", metadata_file);
    if metadata_file.exists() {
        info!("metadata.xml exists, reading...");
        // read and parse
        if let Ok(mut f) = File::open(&metadata_file) {
            let mut buffer = String::new();
            if let Ok(_) = f.read_to_string(&mut buffer) {
                info!("metadata.xml content: {}", buffer);
                //
                match serde_xml_rs::from_str::<ModelMetadata>(buffer.as_str()) {
                    Ok(metadata) => {
                    info!("Parsed metadata.xml: SRS={}, SRSOrigin={}", metadata.SRS, metadata.SRSOrigin);
                        let v: Vec<&str> = metadata.SRS.split(":").collect();
                        info!("SRS split result: {:?}", v);
                        if v.len() > 1 {
                            if v[0] == "ENU" {
                                let v1: Vec<&str> = v[1].split(",").collect();
                                if v1.len() > 1 {
                                    let v1_num = (*v1[0]).parse::<f64>();
                                    let v2_num = v1[1].parse::<f64>();
                                    if v1_num.is_ok() && v2_num.is_ok() {
                                        center_y = v1_num.unwrap();
                                        center_x = v2_num.unwrap();

                                        // Parse and apply SRSOrigin offset
                                        let origin_parts: Vec<&str> =
                                            metadata.SRSOrigin.split(",").collect();
                                        if origin_parts.len() >= 2 {
                                            if let (Ok(offset_x), Ok(offset_y)) = (
                                                origin_parts[0].parse::<f64>(),
                                                origin_parts[1].parse::<f64>(),
                                            ) {
                                                // Parse Z offset (height) if available
                                                let offset_z = if origin_parts.len() >= 3 {
                                                    origin_parts[2].parse::<f64>().unwrap_or(0.0)
                                                } else {
                                                    0.0
                                                };

                                                // Call enu_init to set up GeoTransform for geometry correction
                                                let gdal_data: String = {
                                                    use std::path::Path;
                                                    let exe_dir = ::std::env::current_exe().unwrap();
                                                    Path::new(&exe_dir)
                                                        .parent()
                                                        .unwrap()
                                                        .join("gdal")
                                                        .to_str()
                                                        .unwrap()
                                                        .into()
                                                };
                                                let proj_lib: String = {
                                                    use std::path::Path;
                                                    let exe_dir = ::std::env::current_exe().unwrap();
                                                    Path::new(&exe_dir)
                                                        .parent()
                                                        .unwrap()
                                                        .join("proj")
                                                        .to_str()
                                                        .unwrap()
                                                        .into()
                                                };

                                                unsafe {
                                                    use std::ffi::CString;
                                                    let mut origin_enu = vec![offset_x, offset_y, offset_z];
                                                    let gdal_c_str = CString::new(gdal_data).unwrap();
                                                    let gdal_ptr = gdal_c_str.as_ptr();
                                                    let proj_c_str = CString::new(proj_lib).unwrap();
                                                    let proj_ptr = proj_c_str.as_ptr();
                                                    if !osgb::enu_init(center_x, center_y, origin_enu.as_mut_ptr(), gdal_ptr, proj_ptr) {
                                                        return Err("enu_init failed".to_string());
                                                    }
                                                }

                                                // ENU mode: OSGB vertices are in local coords relative to SRSOrigin.
                                                // Apply SRSOrigin offset via the root tileset transform matrix
                                                // (per-vertex Correction is skipped for ENU).
                                                enu_offset = Some((offset_x, offset_y, offset_z));
                                                // Use the geoid-corrected height from GeoTransform (if geoid is initialized)
                                                let geo_origin_height = unsafe { osgb::get_geo_origin_height() };
                                                origin_height = Some(geo_origin_height);

                                                info!("ENU SRSOrigin offset detected: x={}, y={}, z={}", offset_x, offset_y, offset_z);
                                                info!("Using geographic origin for transform: lon={}, lat={}, h={}", center_x, center_y, geo_origin_height);
                                            } else {
                                                error!("Failed to parse SRSOrigin values");
                                            }
                                        } else {
                                            error!("SRSOrigin format invalid, expected x,y,z");
                                        }
                                    } else {
                                        error!("parse ENU point error");
                                    }
                                } else {
                                    error!("ENU point is not enough");
                                }
                            } else if v[0] == "EPSG" {
                                // call gdal to convert
                                if let Ok(srs) = v[1].parse::<i32>() {
                                    match osgb_utils::parse_source_origin(&metadata.SRSOrigin) {
                                        Ok(mut pt) => {
                                        let gdal_data: String = {
                                            use std::path::Path;
                                            let exe_dir = ::std::env::current_exe().unwrap();
                                            Path::new(&exe_dir)
                                                .parent()
                                                .unwrap()
                                                .join("gdal")
                                                .to_str()
                                                .unwrap()
                                                .into()
                                        };
                                        let proj_lib: String = {
                                            use std::path::Path;
                                            let exe_dir = ::std::env::current_exe().unwrap();
                                            Path::new(&exe_dir)
                                                .parent()
                                                .unwrap()
                                                .join("proj")
                                                .to_str()
                                                .unwrap()
                                                .into()
                                        };
                                        unsafe {
                                            use std::ffi::CString;
                                            let gdal_c_str = CString::new(gdal_data).unwrap();
                                            let gdal_ptr = gdal_c_str.as_ptr();
                                            let proj_c_str = CString::new(proj_lib).unwrap();
                                            let proj_ptr = proj_c_str.as_ptr();
                                            if osgb::epsg_convert(srs, pt.as_mut_ptr(), gdal_ptr, proj_ptr) {
                                                center_x = pt[0];
                                                center_y = pt[1];
                                                // Use the geoid-corrected height from GeoTransform (if geoid is initialized)
                                                // This handles the conversion from orthometric height (China 1985) to ellipsoidal height (WGS84)
                                                let geo_origin_height = osgb::get_geo_origin_height();
                                                origin_height = Some(geo_origin_height);
                                                info!("epsg: x->{}, y->{}, h={} (geoid-corrected from original h={})", pt[0], pt[1], geo_origin_height, pt[2]);
                                            } else {
                                                return Err("EPSG origin conversion failed".to_string());
                                            }
                                        }
                                        }
                                        Err(message) => return Err(message),
                                    }
                                } else {
                                    error!("parse EPSG failed");
                                }
                            //
                            } else {
                                error!("EPSG or ENU is expected in SRS");
                            }
                        } else {
                            // error!("SRS content error");
                            // treat as wkt
                            match osgb_utils::parse_source_origin(&metadata.SRSOrigin) {
                                Ok(mut pt) => {
                                let gdal_data: String = {
                                    use std::path::Path;
                                    let exe_dir = ::std::env::current_exe().unwrap();
                                    Path::new(&exe_dir)
                                        .parent()
                                        .unwrap()
                                        .join("gdal_data")
                                        .to_str()
                                        .unwrap()
                                        .into()
                                };
                                unsafe {
                                    use std::ffi::CString;
                                    let wkt: String = metadata.SRS;
                                    // println!("{:?}", wkt);
                                    let c_str = CString::new(gdal_data).unwrap();
                                    let ptr = c_str.as_ptr();
                                    let wkt_cstr = CString::new(wkt).unwrap();
                                    let wkt_ptr = wkt_cstr.as_ptr();
                                    if osgb::wkt_convert(wkt_ptr, pt.as_mut_ptr(), ptr) {
                                        center_x = pt[0];
                                        center_y = pt[1];
                                        let geo_origin_height = osgb::get_geo_origin_height();
                                        origin_height = Some(geo_origin_height);
                                        info!(
                                            "wkt: x->{}, y->{}, h={}",
                                            pt[0], pt[1], geo_origin_height
                                        );
                                    } else {
                                        return Err("WKT origin conversion failed".to_string());
                                    }
                                }
                                }
                                Err(message) => return Err(message),
                            }
                        }
                    }
                    Err(e) => {
                        error!("parse metadata.xml error: {}", e);
                    }
                }
            } else {
                error!("read {} failed", metadata_file.display());
            }
        } else {
            error!("open {} failed", metadata_file.display());
        }
    } else {
        error!("{} is missing", metadata_file.display());
    }
    let v = parse_osgb_config(config)?;
    if !v.is_null() {
        if let Some(x) = v["x"].as_f64() {
            center_x = x;
        }
        if let Some(y) = v["y"].as_f64() {
            center_y = y;
        }
        if let Some(h) = v["offset"].as_f64() {
            trans_region = Some(h);
        }
        if let Some(lvl) = v["max_lvl"].as_i64() {
            max_lvl = Some(lvl as i32);
        }
    }
    let error_scale = resolve_error_scale(cli_error_scale, &v)?;
    // Log the resolved value here, after config merging, so diagnostics record
    // the value that is actually passed across the Rust/C++ boundary.
    info!(
        "OSGB options: skip_missing={}, error_scale={}",
        skip_missing, error_scale
    );
    let tick = time::SystemTime::now();
    let conversion_result = osgb::osgb_batch_convert(
        &dir, &dir_dest, max_lvl,
        center_x, center_y, trans_region,
        enu_offset, origin_height, enable_texture_compress, enable_simplify, enable_draco, enable_unlit, skip_missing, error_scale, tiles_version)
        .map_err(|error| error.to_string());
    unsafe { fun_c::cleanup_global_resources(); }
    conversion_result?;
    let elap_sec = tick.elapsed().unwrap();
    let tick_num = elap_sec.as_secs() as f64 + elap_sec.subsec_nanos() as f64 * 1e-9;
    info!("task over, cost {:.2} s.", tick_num);
    Ok(())
}

fn convert_shapefile(
    src: &str,
    dest: &str,
    height: &str,
    enable_lod: bool,
    enable_simplify: bool,
    enable_draco: bool,
    tiles_version: &str,
) {
    if height.is_empty() {
        error!("you must set the height field by --height xxx");
        return;
    }
    let tick = std::time::SystemTime::now();

    let ret = shape::shape_batch_convert(
        src,
        dest,
        height,
        enable_lod,
        enable_simplify,
        enable_draco,
        tiles_version,
    );
    if !ret {
        error!("convert shapefile failed");
    } else {
        let elap_sec = tick.elapsed().unwrap();
        let tick_num = elap_sec.as_secs() as f64 + elap_sec.subsec_nanos() as f64 * 1e-9;
        info!("task over, cost {:.2} s.", tick_num);
    }
}

#[cfg(test)]
mod cli_tests {
    use super::{
        add_osgb_options, parse_osgb_config, resolve_error_scale,
        resolve_existing_input, validate_osgb_options,
    };
    use clap::error::ErrorKind;
    use clap::{Arg, ArgMatches, Command};

    fn try_parse_cli_from(args: Vec<&str>) -> Result<ArgMatches, clap::Error> {
        let matches = add_osgb_options(
            Command::new("3dtile")
                .arg(Arg::new("input").long("input").required(true))
                .arg(Arg::new("output").long("output").required(true))
                .arg(
                    Arg::new("format")
                        .long("format")
                        .required(true)
                        .value_parser(["osgb", "shape", "gltf", "b3dm", "fbx"]),
                ),
        )
        .try_get_matches_from(args)?;

        validate_osgb_options(&matches)
            .map_err(|message| clap::Error::raw(ErrorKind::ArgumentConflict, message))?;
        Ok(matches)
    }

    fn base_args(format: &str) -> Vec<&str> {
        vec![
            "3dtile",
            "--input",
            "input",
            "--output",
            "output",
            "--format",
            format,
        ]
    }

    #[test]
    fn parses_osgb_specific_options() {
        let mut args = base_args("osgb");
        args.extend(["--skip-missing", "--error-scale", "1.5"]);

        let matches = try_parse_cli_from(args).unwrap();

        assert!(matches.get_flag("skip-missing"));
        assert_eq!(matches.get_one::<f64>("error-scale"), Some(&1.5));
    }

    #[test]
    fn rejects_error_scale_below_one_during_cli_parsing() {
        let mut args = base_args("osgb");
        args.extend(["--error-scale", "0.5"]);

        let error = try_parse_cli_from(args).unwrap_err();

        assert_eq!(error.kind(), ErrorKind::ValueValidation);
        assert!(error.to_string().contains("greater than or equal to 1.0"));
    }

    #[test]
    fn rejects_non_finite_error_scale_during_cli_parsing() {
        for value in ["NaN", "inf"] {
            let mut args = base_args("osgb");
            args.extend(["--error-scale", value]);

            let error = try_parse_cli_from(args).unwrap_err();

            assert_eq!(error.kind(), ErrorKind::ValueValidation);
            assert!(error.to_string().contains("finite number"));
        }
    }

    #[test]
    fn rejects_osgb_specific_options_for_other_formats() {
        for option in ["--skip-missing", "--error-scale"] {
            let mut args = base_args("fbx");
            args.push(option);
            if option == "--error-scale" {
                args.push("1.5");
            }

            let error = try_parse_cli_from(args).unwrap_err();

            assert_eq!(error.kind(), ErrorKind::ArgumentConflict);
            assert!(error.to_string().contains("only valid with --format osgb"));
        }
    }

    #[test]
    fn resolves_error_scale_with_cli_then_config_then_default_precedence() {
        let config = serde_json::json!({ "error_scale": 2.0 });

        assert_eq!(resolve_error_scale(Some(3.0), &config).unwrap(), 3.0);
        assert_eq!(resolve_error_scale(None, &config).unwrap(), 2.0);
        assert_eq!(
            resolve_error_scale(None, &serde_json::json!({})).unwrap(),
            1.5
        );
    }

    #[test]
    fn rejects_non_numeric_config_error_scale() {
        let config = serde_json::json!({ "error_scale": "large" });
        let error = resolve_error_scale(None, &config).unwrap_err();
        assert!(error.contains("error_scale must be a number"));
        let overridden_error = resolve_error_scale(Some(2.0), &config).unwrap_err();
        assert!(overridden_error.contains("error_scale must be a number"));
    }

    #[test]
    fn rejects_malformed_osgb_config() {
        let error = parse_osgb_config("{not-json").unwrap_err();
        assert!(error.contains("invalid OSGB config JSON"));
    }

    #[test]
    fn missing_input_path_is_a_dispatch_error() {
        let missing = format!(
            "/tmp/3dtiles-definitely-missing-input-{}",
            std::process::id()
        );
        let error = resolve_existing_input(&missing).unwrap_err();
        assert!(error.contains("does not exist"));
    }
}
