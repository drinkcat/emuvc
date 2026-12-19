//! `emuvc`: command line front-end.
//!
//! - `emuvc models` — list device models.
//! - `emuvc descriptors [MODEL]` — show (or `--raw` dump) a model's descriptors.
//! - `emuvc selftest [MODEL]` — stream every format/frame in-process and check frames.
//! - `emuvc usbip [--listen ADDR] [-d MODEL].. [-c CONFIG]` — export devices over USB/IP.
//! - `emuvc usbip-attach [--server ADDR] BUSID` — attach an exported device to vhci-hcd (root).
//! - `emuvc check-frames -f FMT -s WxH FILE` — check the stamps of captured frames.
//! - `emuvc check-meta [--metadata-every N] [--clock-hz HZ] FILE` — check a capture from uvcvideo's
//!   metadata node (`V4L2_META_FMT_D4XX`: whole payload headers).
//! - `emuvc run [-d MODEL].. [-c CONFIG] -- CMD..` — run a program with the libusb shim preloaded.

mod meta;

#[cfg(unix)]
use std::os::unix::process::CommandExt;
use std::path::PathBuf;
use std::process::ExitCode;

use clap::{Parser, Subcommand};

use emuvc_devices::{BusConfig, DEFAULT_MODEL, DeviceConfig, MODELS};
use emuvc_usb::desc::{self, ConfigView, dtype};
use emuvc_usb::{ClockMode, Host, HostConfig};
use emuvc_uvc::host::capture;
use emuvc_uvc::topology::{Transfer, find_video_control_interfaces, parse_function};
use emuvc_video::{PixelFormat, stamp};

#[derive(Parser)]
#[command(name = "emuvc", version, about = "USB Video Class camera emulator")]
struct Cli {
    #[command(subcommand)]
    cmd: Cmd,
}

#[derive(Subcommand)]
enum Cmd {
    /// List device models.
    Models,
    /// Print a model's descriptors as a host enumerates them.
    Descriptors {
        #[arg(default_value = DEFAULT_MODEL)]
        model: String,
        /// Write a raw dump (device + configuration descriptors, the sysfs
        /// `descriptors` format) usable with `generic:FILE`.
        #[arg(long)]
        raw: Option<PathBuf>,
    },
    /// Import `lsusb -v` text: print a summary, or write the rebuilt raw
    /// descriptor dump (usable with `generic:FILE`; or use `lsusb:FILE` directly).
    ImportLsusb {
        file: PathBuf,
        /// Device of the text (default: the first UVC device).
        #[arg(long)]
        device: Option<usize>,
        /// Write the raw dump (device + configuration descriptors) here.
        #[arg(long)]
        raw: Option<PathBuf>,
    },
    /// Stream every format/frame of a device in-process (virtual clock) and
    /// check frame sizes and stamps.
    Selftest {
        #[arg(default_value = DEFAULT_MODEL)]
        model: String,
        /// Bus configuration file instead of a model name.
        #[arg(short, long)]
        config: Option<PathBuf>,
        /// Frames per format/frame.
        #[arg(short, default_value_t = 3)]
        n: usize,
    },
    /// Export emulated devices over USB/IP (server).
    Usbip {
        /// Address to listen on (loopback by default: the server is unauthenticated).
        #[arg(long, default_value = "127.0.0.1:3240")]
        listen: String,
        /// Device model (repeat for several; `generic:FILE` for a dump).
        #[arg(short, long)]
        device: Vec<String>,
        /// Bus configuration file (TOML).
        #[arg(short, long)]
        config: Option<PathBuf>,
        /// realtime or virtual.
        #[arg(long)]
        clock: Option<String>,
    },
    /// Attach a USB/IP exported device to the local vhci-hcd (like `usbip attach`; needs root).
    UsbipAttach {
        #[arg(long, default_value = "127.0.0.1:3240")]
        server: String,
        /// Bus id of the device, e.g. 1-1.
        busid: String,
    },
    /// Check the stamps of frames captured from an emulated camera (e.g.
    /// `v4l2-ctl --stream-to=FILE`): a raw file of back-to-back frames.
    CheckFrames {
        /// yuyv, uyvy, nv12 or grey.
        #[arg(short, long)]
        format: String,
        /// WIDTHxHEIGHT.
        #[arg(short, long)]
        size: String,
        file: PathBuf,
    },
    /// Check what uvcvideo's metadata node captured (`v4l2-ctl --stream-to=FILE` on it) from an
    /// emulated camera whose metadata format copies whole payload headers (V4L2_META_FMT_D4XX): every
    /// frame carries its own index as metadata, or none.
    CheckMeta {
        /// Frames whose index is N - 1 modulo N carry no metadata (`no_metadata_every`), the others do.
        #[arg(long)]
        metadata_every: Option<u32>,
        /// The camera's dwClockFrequency: check the SCR's clock against its SOF counter.
        #[arg(long)]
        clock_hz: Option<u32>,
        file: PathBuf,
    },
    /// Run a program against emulated devices (LD_PRELOADs the libusb shim; on macOS, puts it first
    /// in DYLD_LIBRARY_PATH as libusb-1.0.0.dylib; on Windows, first in PATH as libusb-1.0.dll).
    Run {
        /// Device model (repeat for several; `generic:FILE` for a dump).
        #[arg(short, long)]
        device: Vec<String>,
        /// Bus configuration file (TOML).
        #[arg(short, long)]
        config: Option<PathBuf>,
        /// realtime or virtual.
        #[arg(long)]
        clock: Option<String>,
        /// Path to libemuvc_libusb.so (libemuvc_libusb.dylib on macOS, emuvc_libusb.dll on Windows;
        /// default: next to this binary).
        #[arg(long)]
        shim: Option<PathBuf>,
        #[arg(trailing_var_arg = true, required = true)]
        command: Vec<String>,
    },
}

fn main() -> ExitCode {
    env_logger::Builder::from_env(env_logger::Env::new().filter_or("EMUVC_LOG", "warn")).init();
    let r = match Cli::parse().cmd {
        Cmd::Models => {
            for m in MODELS {
                println!("{:24} {}", m.name, m.description);
            }
            Ok(())
        }
        Cmd::Descriptors { model, raw } => descriptors(&model, raw),
        Cmd::ImportLsusb { file, device, raw } => import_lsusb(&file, device, raw),
        Cmd::Selftest { model, config, n } => selftest(&model, config, n),
        Cmd::Usbip {
            listen,
            device,
            config,
            clock,
        } => usbip(&listen, device, config, clock),
        #[cfg(target_os = "linux")]
        Cmd::UsbipAttach { server, busid } => emuvc_usbip::attach_vhci(server.as_str(), &busid)
            .map(|port| println!("attached {busid} to vhci port {port}"))
            .map_err(|e| format!("attach {busid}: {e}")),
        #[cfg(not(target_os = "linux"))]
        Cmd::UsbipAttach { .. } => Err("usbip-attach needs Linux's vhci-hcd".into()),
        Cmd::CheckFrames { format, size, file } => check_frames(&format, &size, &file),
        Cmd::CheckMeta {
            metadata_every,
            clock_hz,
            file,
        } => check_meta(metadata_every, clock_hz, &file),
        Cmd::Run {
            device,
            config,
            clock,
            shim,
            command,
        } => run(device, config, clock, shim, command),
    };
    match r {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("emuvc: {e}");
            ExitCode::FAILURE
        }
    }
}

fn device_config(model: &str) -> DeviceConfig {
    DeviceConfig::from_spec(model)
}

fn import_lsusb(
    file: &std::path::Path,
    device: Option<usize>,
    raw: Option<PathBuf>,
) -> Result<(), String> {
    let devices = emuvc_devices::lsusb::parse_file(file)?;
    let chosen = emuvc_devices::lsusb::select(&devices, device)?;
    if let Some(path) = raw {
        return std::fs::write(&path, chosen.raw_dump())
            .map_err(|e| format!("{}: {e}", path.display()));
    }
    for (i, d) in devices.iter().enumerate() {
        let dd =
            desc::DeviceDescriptor::parse(&d.descriptors.device).ok_or("bad device descriptor")?;
        let name = |i: u8| d.descriptors.strings.get(&i).map_or("-", String::as_str);
        println!(
            "{}[{i}] bus {} dev {}: {:04x}:{:04x} {} / {}, bcdUSB {:04x}, speed {}, {} config(s){}{}",
            if std::ptr::eq(d, chosen) { "*" } else { " " },
            d.bus,
            d.address,
            dd.vendor_id,
            dd.product_id,
            name(dd.i_manufacturer),
            name(dd.i_product),
            dd.bcd_usb,
            d.speed.map_or("?".to_string(), |s| format!("{s:?}")),
            d.descriptors.configs.len(),
            if d.descriptors.bos.is_some() {
                ", BOS"
            } else {
                ""
            },
            if d.is_uvc() { ", UVC" } else { "" },
        );
        let Some(Ok(view)) = d.descriptors.configs.first().map(|c| ConfigView::parse(c)) else {
            continue;
        };
        for vc in find_video_control_interfaces(&view) {
            match parse_function(&view, vc, d.speed.unwrap_or(emuvc_usb::Speed::High)) {
                Ok(f) => {
                    for vs in &f.streaming {
                        let frames: usize = vs.formats.iter().map(|f| f.frames.len()).sum();
                        println!(
                            "      VC {vc}: VS interface {} with {} format(s), {frames} frame(s)",
                            vs.interface,
                            vs.formats.len()
                        );
                    }
                }
                Err(e) => println!("      VC {vc}: {e}"),
            }
        }
    }
    Ok(())
}

fn hex(b: &[u8]) -> String {
    b.iter()
        .map(|x| format!("{x:02x}"))
        .collect::<Vec<_>>()
        .join(" ")
}

fn descriptors(model: &str, raw: Option<PathBuf>) -> Result<(), String> {
    let host = Host::new(HostConfig {
        clock: ClockMode::Virtual,
        ..Default::default()
    });
    let info = host
        .attach(emuvc_devices::build(&device_config(model))?)
        .map_err(|e| e.to_string())?;
    if let Some(path) = raw {
        let mut out = info.device_descriptor.clone();
        info.configs.iter().for_each(|c| out.extend_from_slice(c));
        return std::fs::write(&path, out).map_err(|e| format!("{}: {e}", path.display()));
    }
    println!("{} ({:?} speed)", info.name, info.speed);
    for (label, s) in [
        ("manufacturer", &info.manufacturer),
        ("product", &info.product),
        ("serial", &info.serial),
    ] {
        println!("  {label:13} {}", s.as_deref().unwrap_or("-"));
    }
    println!("device: {}", hex(&info.device_descriptor));
    for c in &info.configs {
        println!("configuration ({} bytes):", c.len());
        for item in desc::split(c) {
            let Ok((off, d)) = item else {
                println!("  (malformed)");
                break;
            };
            let name = match d[1] {
                dtype::CONFIG => "CONFIG",
                dtype::INTERFACE => "INTERFACE",
                dtype::ENDPOINT => "ENDPOINT",
                dtype::INTERFACE_ASSOCIATION => "IAD",
                dtype::CS_INTERFACE => "CS_INTERFACE",
                dtype::CS_ENDPOINT => "CS_ENDPOINT",
                _ => "?",
            };
            println!("  {off:04x} {name:12} {}", hex(d));
        }
    }
    if let Some(bos) = &info.bos {
        println!("bos: {}", hex(bos));
    }
    Ok(())
}

fn selftest(model: &str, config: Option<PathBuf>, n: usize) -> Result<(), String> {
    let cfg = match config {
        Some(p) => BusConfig::from_toml(
            &std::fs::read_to_string(&p).map_err(|e| format!("{}: {e}", p.display()))?,
        )?,
        None => BusConfig {
            devices: vec![device_config(model)],
            ..Default::default()
        },
    };
    let host = Host::new(HostConfig {
        clock: ClockMode::Virtual,
        seed: cfg.seed,
        ..Default::default()
    });
    let mut failures = 0;
    for d in &cfg.devices {
        let info = host
            .attach(emuvc_devices::build(d)?)
            .map_err(|e| format!("{}: enumeration failed: {e}", d.model))?;
        println!("{} ({:03}:{:03})", info.name, info.bus_number, info.address);
        let view = ConfigView::parse(&info.configs[0]).map_err(|e| e.to_string())?;
        for vc in find_video_control_interfaces(&view) {
            let f = parse_function(&view, vc, info.speed).map_err(|e| e.to_string())?;
            for vs in &f.streaming {
                for fmt in &vs.formats {
                    let pf = emuvc_uvc::stream::pixel_format(&fmt.kind);
                    for fr in &fmt.frames {
                        let label = format!(
                            "  VS{} format {} frame {:2} {:>6} {:4}x{:<4} {:5.1} fps",
                            vs.interface,
                            fmt.index,
                            fr.index,
                            pf.map_or("?".into(), |p| format!("{p:?}")),
                            fr.width,
                            fr.height,
                            1e7 / fr.default_interval.max(1) as f64
                        );
                        let Some(pf) = pf else {
                            println!("{label}: skipped (no frame generator)");
                            continue;
                        };
                        match capture(&host, info.id, vs, fmt.index, fr.index, n) {
                            Ok(c) => {
                                let expect = pf.frame_size(fr.width, fr.height);
                                let mut bad = 0;
                                let mut prev: Option<u32> = None;
                                let mut gaps = 0;
                                for (data, err) in &c.frames {
                                    let s = stamp::decode_frame(
                                        pf,
                                        data,
                                        fr.width as usize,
                                        fr.height as usize,
                                    );
                                    if *err
                                        || s.is_none()
                                        || expect.is_some_and(|e| e != data.len())
                                    {
                                        bad += 1;
                                    }
                                    if let (Some(p), Some(s)) = (prev, s) {
                                        gaps += (s != p + 1) as usize;
                                    }
                                    prev = s.or(prev);
                                }
                                let transfer = match vs.transfer {
                                    Transfer::Isochronous { .. } => format!("alt {:2}", c.alt),
                                    Transfer::Bulk { .. } => "bulk".into(),
                                };
                                let ok = bad == 0 && gaps == 0;
                                failures += !ok as usize;
                                println!(
                                    "{label}: {transfer}, {:5} B/payload, {} frames, {bad} bad, {gaps} gaps{}",
                                    c.commit.max_payload_transfer_size,
                                    c.frames.len(),
                                    if ok { "" } else { "  FAIL" }
                                );
                            }
                            Err(e) => {
                                failures += 1;
                                println!("{label}: FAIL ({e})");
                            }
                        }
                    }
                }
            }
        }
    }
    if failures > 0 {
        Err(format!("{failures} failure(s)"))
    } else {
        Ok(())
    }
}

fn run(
    device: Vec<String>,
    config: Option<PathBuf>,
    clock: Option<String>,
    shim: Option<PathBuf>,
    command: Vec<String>,
) -> Result<(), String> {
    let shim = match shim.or_else(|| std::env::var_os("EMUVC_SHIM").map(PathBuf::from)) {
        Some(s) => s,
        None => std::env::current_exe()
            .map_err(|e| e.to_string())?
            .with_file_name(if cfg!(target_os = "macos") {
                "libemuvc_libusb.dylib"
            } else if cfg!(windows) {
                "emuvc_libusb.dll"
            } else {
                "libemuvc_libusb.so"
            }),
    };
    if !shim.exists() {
        return Err(format!(
            "{} not found (cargo build -p emuvc-libusb, or pass --shim)",
            shim.display()
        ));
    }
    let shim = shim.canonicalize().map_err(|e| e.to_string())?;
    let mut cmd = std::process::Command::new(&command[0]);
    cmd.args(&command[1..]);
    if !device.is_empty() {
        cmd.env("EMUVC_DEVICE", device.join(","));
    }
    if let Some(c) = config {
        cmd.env("EMUVC_CONFIG", c);
    }
    if let Some(c) = clock {
        cmd.env("EMUVC_CLOCK", c);
    }
    exec_with_shim(cmd, &shim, &command[0])
}

/// Runs `cmd` with the shim preloaded, in place of this process.
#[cfg(all(unix, not(target_os = "macos")))]
fn exec_with_shim(
    mut cmd: std::process::Command,
    shim: &std::path::Path,
    name: &str,
) -> Result<(), String> {
    let preload = match std::env::var("LD_PRELOAD") {
        Ok(p) if !p.is_empty() => format!("{}:{p}", shim.display()),
        _ => shim.display().to_string(),
    };
    cmd.env("LD_PRELOAD", preload);
    Err(format!("{name}: {}", cmd.exec()))
}

/// macOS binds a program's libusb calls to libusb-1.0.0.dylib by name (two-level namespace), so
/// preloading the shim (DYLD_INSERT_LIBRARIES) would not replace them. dyld looks for a library's
/// file name in DYLD_LIBRARY_PATH first, whatever its full path: link the shim under that name in a
/// directory of its own, first there, and run `cmd` in place of this process. macOS drops DYLD_*
/// variables for its own protected programs (/usr/bin, /bin/sh...), so a shell script in between
/// loses it.
#[cfg(target_os = "macos")]
fn exec_with_shim(
    mut cmd: std::process::Command,
    shim: &std::path::Path,
    name: &str,
) -> Result<(), String> {
    let dir = shim.with_file_name("emuvc-shim");
    std::fs::create_dir_all(&dir).map_err(|e| format!("{}: {e}", dir.display()))?;
    let lib = dir.join("libusb-1.0.0.dylib");
    let _ = std::fs::remove_file(&lib);
    std::os::unix::fs::symlink(shim, &lib).map_err(|e| format!("{}: {e}", lib.display()))?;
    let mut path = vec![dir];
    path.extend(std::env::split_paths(
        &std::env::var_os("DYLD_LIBRARY_PATH").unwrap_or_default(),
    ));
    cmd.env(
        "DYLD_LIBRARY_PATH",
        std::env::join_paths(path).map_err(|e| e.to_string())?,
    );
    Err(format!("{name}: {}", cmd.exec()))
}

/// Windows has no preloading: a program loads the first libusb-1.0.dll it finds, from its own
/// directory, then the system ones, then PATH. Copy the shim under that name into a directory of
/// its own, first in PATH, and run `cmd` to its end. A libusb-1.0.dll next to the program still wins.
#[cfg(windows)]
fn exec_with_shim(
    mut cmd: std::process::Command,
    shim: &std::path::Path,
    name: &str,
) -> Result<(), String> {
    let dir = shim.with_file_name("emuvc-shim");
    std::fs::create_dir_all(&dir).map_err(|e| format!("{}: {e}", dir.display()))?;
    let dll = dir.join("libusb-1.0.dll");
    std::fs::copy(shim, &dll).map_err(|e| format!("{}: {e}", dll.display()))?;
    let mut path = vec![dir];
    path.extend(std::env::split_paths(
        &std::env::var_os("PATH").unwrap_or_default(),
    ));
    cmd.env(
        "PATH",
        std::env::join_paths(path).map_err(|e| e.to_string())?,
    );
    let status = cmd.status().map_err(|e| format!("{name}: {e}"))?;
    match status.code() {
        Some(0) => Ok(()),
        Some(c) => std::process::exit(c),
        None => Err(format!("{name}: {status}")),
    }
}

fn usbip(
    listen: &str,
    device: Vec<String>,
    config: Option<PathBuf>,
    clock: Option<String>,
) -> Result<(), String> {
    let mut cfg = match config {
        Some(p) => BusConfig::from_toml(
            &std::fs::read_to_string(&p).map_err(|e| format!("{}: {e}", p.display()))?,
        )?,
        None => BusConfig::default(),
    };
    cfg.devices.extend(device.iter().map(|d| device_config(d)));
    if cfg.devices.is_empty() {
        cfg.devices.push(device_config(DEFAULT_MODEL));
    }
    match clock.as_deref() {
        None => {}
        Some("virtual") => cfg.clock = ClockMode::Virtual,
        Some("realtime") => cfg.clock = ClockMode::Realtime,
        Some(c) => return Err(format!("unknown clock {c:?} (realtime or virtual)")),
    }
    let host = std::sync::Arc::new(Host::new(HostConfig {
        clock: cfg.clock,
        seed: cfg.seed,
        ..Default::default()
    }));
    for d in &cfg.devices {
        let info = host
            .attach(emuvc_devices::build(d)?)
            .map_err(|e| format!("{}: enumeration failed: {e}", d.model))?;
        println!(
            "exporting {} as busid {}-{}",
            info.name, info.bus_number, info.port
        );
    }
    let listener = std::net::TcpListener::bind(listen).map_err(|e| format!("{listen}: {e}"))?;
    println!(
        "usbip server listening on {}",
        listener.local_addr().map_err(|e| e.to_string())?
    );
    emuvc_usbip::serve(host, listener).map_err(|e| e.to_string())
}

fn check_frames(format: &str, size: &str, file: &std::path::Path) -> Result<(), String> {
    let pf = match format {
        "yuyv" => PixelFormat::Yuyv,
        "uyvy" => PixelFormat::Uyvy,
        "nv12" => PixelFormat::Nv12,
        "grey" | "gray" => PixelFormat::Grey8,
        _ => return Err(format!("unsupported raw format {format:?}")),
    };
    let (w, h) = size
        .split_once('x')
        .and_then(|(w, h)| Some((w.parse::<u16>().ok()?, h.parse::<u16>().ok()?)))
        .ok_or("bad size")?;
    let frame_len = pf.frame_size(w, h).unwrap();
    let data = std::fs::read(file).map_err(|e| format!("{}: {e}", file.display()))?;
    let (mut prev, mut bad, mut gaps) = (None::<u32>, 0, 0);
    for f in data.chunks_exact(frame_len) {
        match stamp::decode_frame(pf, f, w as usize, h as usize) {
            Some(s) => {
                gaps += prev.is_some_and(|p| s != p.wrapping_add(1)) as usize;
                prev = Some(s);
            }
            None => bad += 1,
        }
    }
    let n = data.len() / frame_len;
    println!(
        "RESULT frames={n} bad={bad} gaps={gaps} trailing_bytes={}",
        data.len() % frame_len
    );
    if n == 0 || bad > 0 || data.len() % frame_len != 0 {
        Err("frame check failed".into())
    } else {
        Ok(())
    }
}

fn check_meta(
    metadata_every: Option<u32>,
    clock_hz: Option<u32>,
    file: &std::path::Path,
) -> Result<(), String> {
    let data = std::fs::read(file).map_err(|e| format!("{}: {e}", file.display()))?;
    let blocks = meta::parse(&data)?;
    let r = meta::check(&blocks, metadata_every, clock_hz);
    for e in &r.errors {
        println!("  {e}");
    }
    println!(
        "RESULT blocks={} frames={} with_metadata={} without_metadata={} errors={}",
        r.blocks,
        r.frames,
        r.with_metadata,
        r.without_metadata,
        r.errors.len()
    );
    if r.frames == 0 || !r.errors.is_empty() {
        Err("metadata check failed".into())
    } else {
        Ok(())
    }
}
