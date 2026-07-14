use std::path::Path;

pub fn path_to_utf8<'a>(path: &'a Path, label: &str) -> Result<&'a str, String> {
    // The C++ FFI consumes NUL-terminated UTF-8 strings. Reject paths that
    // cannot satisfy that contract instead of panicking at to_str().unwrap() or
    // silently changing filesystem bytes through to_string_lossy().
    path.to_str()
        .ok_or_else(|| format!("{label} is not valid UTF-8: {}", path.display()))
}

pub fn decode_json_bytes(bytes: Vec<u8>, source: &str) -> Result<String, String> {
    String::from_utf8(bytes)
        .map_err(|error| format!("C++ returned non-UTF-8 tileset JSON for {source}: {error}"))
}

pub fn parse_source_origin(value: &str) -> Result<[f64; 3], String> {
    let components: Vec<&str> = value.split(',').map(str::trim).collect();
    if !(components.len() == 2 || components.len() == 3) {
        return Err(format!(
            "SRSOrigin must contain x,y or x,y,z, got {value}"
        ));
    }

    let mut origin = [0.0; 3];
    for (index, component) in components.iter().enumerate() {
        origin[index] = component.parse::<f64>().map_err(|_| {
            format!("SRSOrigin component {} is not a number: {component}", index + 1)
        })?;
        if !origin[index].is_finite() {
            return Err(format!(
                "SRSOrigin component {} must be finite, got {component}",
                index + 1
            ));
        }
    }
    Ok(origin)
}

fn percent_encode_uri_path(path: &str) -> String {
    let mut encoded = String::with_capacity(path.len());
    for byte in path.bytes() {
        // RFC 3986 unreserved characters and '/' are safe in a relative path.
        // Everything else is encoded byte-by-byte using uppercase hex so '#',
        // '?', '%' and non-ASCII UTF-8 cannot change URI interpretation.
        if byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'.' | b'_' | b'~' | b'/') {
            encoded.push(byte as char);
        } else {
            const HEX: &[u8; 16] = b"0123456789ABCDEF";
            encoded.push('%');
            encoded.push(HEX[(byte >> 4) as usize] as char);
            encoded.push(HEX[(byte & 0x0f) as usize] as char);
        }
    }
    encoded
}

pub fn validate_error_scale(value: f64) -> Result<(), String> {
    if value.is_finite() && value >= 1.0 {
        Ok(())
    } else {
        Err(format!(
            "error-scale must be a finite number greater than or equal to 1.0, got {value}"
        ))
    }
}

pub fn relative_tileset_uri(path: &Path, output_root: &Path) -> Result<String, String> {
    // Path::strip_prefix compares components instead of textual prefixes, so
    // `/out/a` never accidentally matches `/out/abc`. On Windows it also
    // understands drive letters and native separators before URI normalization.
    let relative = path.strip_prefix(output_root).map_err(|_| {
        format!(
            "tile output {} is not inside output root {}",
            path.display(),
            output_root.display()
        )
    })?;
    let normalized = path_to_utf8(relative, "relative tile output path")?.replace('\\', "/");
    let normalized = normalized.trim_matches('/');
    if normalized.is_empty() {
        return Err("tile output path cannot equal the output root".to_string());
    }
    Ok(format!(
        "./{}/tileset.json",
        percent_encode_uri_path(normalized)
    ))
}

#[cfg(test)]
mod tests {
    use super::{
        decode_json_bytes, parse_source_origin, path_to_utf8, relative_tileset_uri,
        validate_error_scale,
    };
    use std::path::Path;

    #[test]
    fn validates_error_scale_before_entering_ffi() {
        assert!(validate_error_scale(1.0).is_ok());
        assert!(validate_error_scale(1.5).is_ok());
        assert!(validate_error_scale(0.5).is_err());
        assert!(validate_error_scale(f64::INFINITY).is_err());
        assert!(validate_error_scale(f64::NAN).is_err());
    }

    #[test]
    fn parses_two_or_three_component_source_origin_without_ffi_overrun() {
        assert_eq!(parse_source_origin("100,200").unwrap(), [100.0, 200.0, 0.0]);
        assert_eq!(
            parse_source_origin("100,200,30").unwrap(),
            [100.0, 200.0, 30.0]
        );
        assert!(parse_source_origin("100").is_err());
        assert!(parse_source_origin("100,invalid").is_err());
    }

    #[test]
    fn builds_relative_tileset_uri_from_path_components() {
        let uri = relative_tileset_uri(
            Path::new("/tmp/output/Data/Tile_0"),
            Path::new("/tmp/output"),
        )
        .unwrap();
        assert_eq!(uri, "./Data/Tile_0/tileset.json");
        assert!(relative_tileset_uri(
            Path::new("/tmp/output-other/Data/Tile_0"),
            Path::new("/tmp/output"),
        )
        .is_err());

        let encoded = relative_tileset_uri(
            Path::new("/tmp/output/Data/Tile #1%?"),
            Path::new("/tmp/output"),
        )
        .unwrap();
        assert_eq!(encoded, "./Data/Tile%20%231%25%3F/tileset.json");
    }

    #[test]
    fn rejects_invalid_utf8_in_ffi_json() {
        assert_eq!(decode_json_bytes(b"{}".to_vec(), "Tile_0").unwrap(), "{}");
        let error = decode_json_bytes(vec![0xff], "Tile_0").unwrap_err();
        assert!(error.contains("Tile_0"));
        assert!(error.contains("UTF-8"));
    }

    #[cfg(unix)]
    #[test]
    fn rejects_non_utf8_filesystem_paths_without_panicking() {
        use std::ffi::OsString;
        use std::os::unix::ffi::OsStringExt;

        let path = std::path::PathBuf::from(OsString::from_vec(vec![b'T', 0xff]));
        assert!(path_to_utf8(&path, "OSGB tile directory").is_err());
    }
}
