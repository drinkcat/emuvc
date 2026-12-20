use std::path::PathBuf;

use emuvc_devices::lsusb::{parse, parse_file};
use emuvc_devices::{DeviceConfig, build};
use emuvc_usb::Speed;
use emuvc_usb::desc::ConfigView;
use emuvc_uvc::topology::find_video_control_interfaces;

fn fixtures() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../tests/fixtures")
}

fn truth() -> Vec<u8> {
    std::fs::read(fixtures().join("30c9_0052.descriptors.bin")).unwrap()
}

#[test]
fn round_trip_emulated_webcam() {
    let bin = truth();
    let devs = parse_file(&fixtures().join("lsusb/30c9_0052-emulated.txt")).unwrap();
    assert_eq!(devs.len(), 1);
    let d = &devs[0];
    assert_eq!(d.speed, Some(Speed::High));
    assert_eq!(d.descriptors.device, &bin[..18]);
    assert_eq!(d.descriptors.configs, vec![bin[18..].to_vec()]);
    assert_eq!(
        d.descriptors.bos.as_deref(),
        Some(
            std::fs::read(fixtures().join("30c9_0052.bos.bin"))
                .unwrap()
                .as_slice()
        )
    );
}

#[test]
fn round_trip_real_webcam() {
    let bin = truth();
    let devs = parse_file(&fixtures().join("lsusb/30c9_0052-real.txt")).unwrap();
    let d = &devs[0];
    assert_eq!(d.descriptors.device, &bin[..18]);
    assert_eq!(d.descriptors.configs, vec![bin[18..].to_vec()]);
    assert_eq!(d.descriptors.bos, None);
    assert_eq!(
        d.descriptors.strings.get(&2).map(String::as_str),
        Some("Integrated RGB Camera")
    );
}

fn check_camera(path: PathBuf) {
    let devs = parse_file(&path).unwrap_or_else(|e| panic!("{e}"));
    let d = &devs[0];
    let view = ConfigView::parse(&d.descriptors.configs[0]).unwrap();
    assert!(
        !find_video_control_interfaces(&view).is_empty(),
        "{}: no VideoControl interface",
        path.display()
    );
    let cfg = DeviceConfig {
        descriptors: Some(path.clone()),
        ..DeviceConfig::model("lsusb")
    };
    build(&cfg).unwrap_or_else(|e| panic!("{}: {e}", path.display()));
}

#[test]
fn libuvc_cameras_parse_and_build() {
    let dir = fixtures().join("lsusb/libuvc-cameras");
    let mut n = 0;
    for e in std::fs::read_dir(dir).unwrap() {
        let p = e.unwrap().path();
        if p.extension().is_none_or(|x| x != "txt") {
            continue;
        }
        if p.file_name().unwrap().to_string_lossy().contains("_ctrls") {
            // V4L2 control listings, not lsusb output.
            assert!(parse_file(&p).is_err());
            continue;
        }
        check_camera(p);
        n += 1;
    }
    assert_eq!(n, 5);
}

/// bNumCompressionPattern of each still image frame descriptor (VS, subtype 3) of a dump.
fn still_compression_counts(name: &str) -> Vec<u8> {
    let p = fixtures().join("lsusb/libuvc-cameras").join(name);
    let cfg = parse_file(&p).unwrap()[0].descriptors.configs[0].clone();
    let (mut pos, mut vs, mut out) = (0, false, Vec::new());
    while pos + 2 <= cfg.len() && cfg[pos] >= 2 {
        let d = &cfg[pos..pos + cfg[pos] as usize];
        match d[1] {
            4 => vs = d[5] == 0x0e && d[6] == 2,
            0x24 if vs && d[2] == 3 => out.push(d[5 + 4 * d[4] as usize]),
            _ => {}
        }
        pos += d.len();
    }
    out
}

/// Old lsusb printed bNumImageSizePatterns where bNumCompressionPatterns belongs (6, 9, 18 below);
/// the bCompression values it printed, as many as bLength holds, give the real counts.
#[test]
fn still_frame_compression_counts() {
    assert_eq!(still_compression_counts("ms_lifecam_show.txt"), [0, 0]);
    assert_eq!(still_compression_counts("quickcampro9000.txt"), [1, 5]);
}

#[test]
fn issue_dumps_parse_and_build() {
    let p = fixtures().join("lsusb/issues/67-05a3_8830.txt");
    check_camera(p.clone());
    let d = &parse_file(&p).unwrap()[0];
    // wTotalLength is as printed (897), whatever the bytes add up to.
    assert_eq!(
        u16::from_le_bytes([d.descriptors.configs[0][2], d.descriptors.configs[0][3]]),
        897
    );
}

/// The stereo camera of libuvc#302: two video functions (VC interfaces 0 and 2), each emulated, then an
/// ADB interface the emulator leaves alone.
#[test]
fn stereo_camera_two_functions() {
    let p = fixtures().join("lsusb/issues/302-0001_c002.txt");
    check_camera(p.clone());
    let d = &parse_file(&p).unwrap()[0];
    let view = ConfigView::parse(&d.descriptors.configs[0]).unwrap();
    assert_eq!(find_video_control_interfaces(&view), [0, 2]);
    assert_eq!(view.interfaces.len(), 5);
}

/// The uvlook mini (libuvc PR #371): its class-specific VideoStreaming descriptors follow the bulk
/// endpoint, and lsusb prints them as raw `INTERFACE CLASS:` lines. They must stay there.
#[test]
fn cs_interface_descriptors_after_endpoint() {
    let p = fixtures().join("lsusb/issues/371-13d3_784b.txt");
    check_camera(p.clone());
    let cfg = parse_file(&p).unwrap()[0].descriptors.configs[0].clone();
    // wTotalLength is as printed (449): the device has 5 bytes more than lsusb printed.
    assert_eq!(u16::from_le_bytes([cfg[2], cfg[3]]), 0x01c1);
    let ep = cfg
        .windows(3)
        .position(|w| w == [7, 5, 0x81])
        .expect("bulk endpoint 0x81");
    // The VS input header (2 formats, endpoint 0x81) right after it, then every VS descriptor: they add
    // up to the header's wTotalLength (286), the color matching descriptor last.
    let vs = &cfg[ep + 7..];
    assert_eq!(&vs[..7], &[0x0f, 0x24, 0x01, 0x02, 0x1e, 0x01, 0x81]);
    assert_eq!(vs.len(), 0x011e);
    assert_eq!(&vs[vs.len() - 6..], &[0x06, 0x24, 0x0d, 0x01, 0x01, 0x04]);
}

#[test]
fn multiple_devices() {
    let a = std::fs::read_to_string(fixtures().join("lsusb/30c9_0052-emulated.txt")).unwrap();
    let b = std::fs::read_to_string(fixtures().join("lsusb/30c9_0052-real.txt")).unwrap();
    let devs = parse(&format!("{a}\n{b}")).unwrap();
    assert_eq!(devs.len(), 2);
    assert_eq!((devs[1].bus, devs[1].address), (3, 3));
}
