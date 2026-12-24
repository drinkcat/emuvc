// avf_capture: a camera's frames through AVFoundation, macOS's own camera stack (its UVC driver,
// not libusb), checked against emuvc's frame stamps (crates/emuvc-video/src/stamp.rs).
//
//   avf_capture --list
//   avf_capture --name SUBSTR | --device VID:PID [--format FOURCC] [--size WxH] [--fps N] [-n FRAMES] [-t SECONDS]
//               [--max-gaps N] [--skip N]
//
// --format picks the camera format by its media subtype as AVFoundation names it (`--list`
// shows them, such as 'yuvs', '2vuy' or '420v'); AVFoundation converts every format to 4:2:0 for
// us, so the stamp is read from the luma plane. Passes when FRAMES frames
// arrive within SECONDS, every one with a valid stamp, stamps increasing by at most 1 + N, after
// --skip frames that are not checked (a stream's start can stutter while macOS ramps up).
// Build: swiftc -O avf_capture.swift with an embedded Info.plist (see scripts/macos-usbip-test.sh):
// without NSCameraUsageDescription macOS kills a process that asks for the camera.
import AVFoundation
import CoreMedia
import CoreVideo
import Foundation

setvbuf(stdout, nil, _IOLBF, 0)

func usage() -> Never {
  fputs("usage: avf_capture --list | --name SUBSTR | --device VID:PID [--format FOURCC] [--size WxH] [--fps N]"
    + " [-n FRAMES] [-t SECONDS] [--max-gaps N] [--skip N]\n", stderr)
  exit(2)
}

var list = false
var name: String?
var device: String?
var fourcc: String?
var width = 640, height = 480, fps = 30, frames = 30, maxGaps = 0, skip = 0
var timeout = 20.0
var args = CommandLine.arguments.dropFirst()
func value() -> String {
  guard let v = args.popFirst() else { usage() }
  return v
}
while let a = args.popFirst() {
  switch a {
  case "--list": list = true
  case "--name": name = value()
  case "--device":
    // AVFoundation's modelID: "UVC Camera VendorID_4617 ProductID_1", in decimal.
    let p = value().split(separator: ":").compactMap { UInt16($0, radix: 16) }
    guard p.count == 2 else { usage() }
    device = "VendorID_\(p[0]) ProductID_\(p[1])"
  case "--format": fourcc = value()
  case "--size":
    let p = value().split(separator: "x").compactMap { Int($0) }
    guard p.count == 2 else { usage() }
    (width, height) = (p[0], p[1])
  case "--fps": guard let v = Int(value()) else { usage() }; fps = v
  case "-n": guard let v = Int(value()) else { usage() }; frames = v
  case "-t": guard let v = Double(value()) else { usage() }; timeout = v
  case "--max-gaps": guard let v = Int(value()) else { usage() }; maxGaps = v
  case "--skip": guard let v = Int(value()) else { usage() }; skip = v
  default: usage()
  }
}
if !list && name == nil && device == nil { usage() }

func fourccString(_ v: FourCharCode) -> String {
  String([24, 16, 8, 0].map { Character(UnicodeScalar(UInt8((v >> $0) & 0xff))) })
}

// ---- frame stamp (crates/emuvc-video/src/stamp.rs), as tests/libuvc/stream_test.c reads it ----
let cells = 42
func crc8(_ d: [UInt8]) -> UInt8 {
  var crc: UInt8 = 0
  for b in d {
    crc ^= b
    for _ in 0..<8 { crc = crc & 0x80 != 0 ? (crc << 1) ^ 0x07 : crc << 1 }
  }
  return crc
}
func decodeLuma(_ luma: UnsafePointer<UInt8>, _ w: Int, _ h: Int, _ stride: Int) -> UInt32? {
  let band = min(max(h / 10, 8) & ~1, h)
  guard w >= cells, band > 0 else { return nil }
  let y0 = band / 4, y1 = band - band / 4
  var bits = [Bool](repeating: false, count: cells)
  for i in 0..<cells {
    let cx0 = i * w / cells, cx1 = (i + 1) * w / cells
    let q = (cx1 - cx0) / 4
    let x0 = cx0 + q, x1 = max(cx1 - q, cx0 + q + 1)
    var sum = 0
    for y in y0..<y1 { for x in x0..<x1 { sum += Int(luma[y * stride + x]) } }
    bits[i] = sum >= 128 * (y1 - y0) * (x1 - x0)
  }
  guard bits[0], !bits[41] else { return nil }
  var payload: UInt64 = 0
  for i in 1...40 { payload = payload << 1 | (bits[i] ? 1 : 0) }
  let v = UInt32(truncatingIfNeeded: payload >> 8)
  let be = [24, 16, 8, 0].map { UInt8((v >> $0) & 0xff) }
  return UInt8(payload & 0xff) == crc8(be) ? v : nil
}

let status = AVCaptureDevice.authorizationStatus(for: .video)
let statusName = [0: "notDetermined", 1: "restricted", 2: "denied", 3: "authorized"][status.rawValue]
print("camera access: \(statusName ?? "\(status.rawValue)")")

let devices = AVCaptureDevice.DiscoverySession(
  deviceTypes: [.external], mediaType: .video, position: .unspecified
).devices
print("devices: \(devices.count)")

if list {
  for d in devices {
    print("- \(d.localizedName) [\(d.modelID)] by \(d.manufacturer), id \(d.uniqueID)")
    for f in d.formats {
      let dim = CMVideoFormatDescriptionGetDimensions(f.formatDescription)
      let rates = f.videoSupportedFrameRateRanges.map { "\($0.minFrameRate)-\($0.maxFrameRate)" }
      print("    '\(fourccString(CMFormatDescriptionGetMediaSubType(f.formatDescription)))'"
        + " \(dim.width)x\(dim.height) fps \(rates.joined(separator: ","))")
    }
  }
  exit(0)
}

guard let dev = devices.first(where: {
  if let n = name { return $0.localizedName.localizedCaseInsensitiveContains(n) }
  return $0.modelID.hasSuffix(device!)
}) else {
  print("FAIL: no camera \(name.map { "named *\($0)*" } ?? device!)")
  exit(1)
}
guard let format = dev.formats.first(where: { f in
  let dim = CMVideoFormatDescriptionGetDimensions(f.formatDescription)
  return Int(dim.width) == width && Int(dim.height) == height
    && (fourcc == nil || fourccString(CMFormatDescriptionGetMediaSubType(f.formatDescription)) == fourcc)
}) else {
  print("FAIL: \(dev.localizedName) has no format \(fourcc ?? "*") \(width)x\(height)")
  exit(1)
}

if status == .notDetermined {
  let done = DispatchSemaphore(value: 0)
  AVCaptureDevice.requestAccess(for: .video) { ok in
    print("access requested: \(ok ? "granted" : "refused")")
    done.signal()
  }
  if done.wait(timeout: .now() + 10) == .timedOut { print("access request: no answer in 10 s") }
}

final class Frames: NSObject, AVCaptureVideoDataOutputSampleBufferDelegate {
  let lock = NSLock()
  var skipped = 0, count = 0, unstamped = 0, dropped = 0, badGaps = 0
  var stamps: [UInt32] = []
  var first: Date?, last: Date?
  let done = DispatchSemaphore(value: 0)

  func captureOutput(_ output: AVCaptureOutput, didOutput sb: CMSampleBuffer,
                     from connection: AVCaptureConnection) {
    guard let pb = CMSampleBufferGetImageBuffer(sb) else { return }
    CVPixelBufferLockBaseAddress(pb, .readOnly)
    defer { CVPixelBufferUnlockBaseAddress(pb, .readOnly) }
    var stamp: UInt32?
    if let base = CVPixelBufferGetBaseAddressOfPlane(pb, 0) {
      stamp = decodeLuma(base.assumingMemoryBound(to: UInt8.self),
                         CVPixelBufferGetWidthOfPlane(pb, 0), CVPixelBufferGetHeightOfPlane(pb, 0),
                         CVPixelBufferGetBytesPerRowOfPlane(pb, 0))
    }
    lock.lock()
    defer { lock.unlock() }
    if skipped < skip {
      skipped += 1
      return
    }
    guard count < frames else { return }
    let now = Date()
    if first == nil { first = now }
    last = now
    count += 1
    if let s = stamp {
      if let p = stamps.last, s <= p || Int(s - p) > 1 + maxGaps {
        badGaps += 1
        print("stamp \(p) -> \(s)")
      }
      stamps.append(s)
    } else {
      unstamped += 1
    }
    if count == frames { done.signal() }
  }

  func captureOutput(_ output: AVCaptureOutput, didDrop sb: CMSampleBuffer,
                     from connection: AVCaptureConnection) {
    lock.lock()
    dropped += 1
    lock.unlock()
  }
}

let session = AVCaptureSession()
let delegate = Frames()
do {
  session.beginConfiguration()
  let input = try AVCaptureDeviceInput(device: dev)
  guard session.canAddInput(input) else { print("FAIL: cannot add the camera"); exit(1) }
  session.addInput(input)
  let output = AVCaptureVideoDataOutput()
  output.alwaysDiscardsLateVideoFrames = false
  output.videoSettings = [
    kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
  ]
  output.setSampleBufferDelegate(delegate, queue: DispatchQueue(label: "frames"))
  guard session.canAddOutput(output) else { print("FAIL: cannot add the output"); exit(1) }
  session.addOutput(output)
  session.commitConfiguration()
  // After the session takes the input, which would otherwise reset the format to its preset's;
  // held until it runs.
  try dev.lockForConfiguration()
  dev.activeFormat = format
  // AVFoundation reports a UVC frame interval of 333333 (100 ns units) as 30.00003 fps.
  if let range = format.videoSupportedFrameRateRanges.first(where: {
    abs($0.maxFrameRate - Double(fps)) < 0.01
  }) {
    dev.activeVideoMinFrameDuration = range.minFrameDuration
    dev.activeVideoMaxFrameDuration = range.minFrameDuration
  } else {
    print("no \(fps) fps in \(format.videoSupportedFrameRateRanges), keeping the default")
  }
  session.startRunning()
  dev.unlockForConfiguration()
} catch {
  print("FAIL: \(error)")
  exit(1)
}
let active = dev.activeFormat
let dim = CMVideoFormatDescriptionGetDimensions(active.formatDescription)
print("streaming \(dev.localizedName): '\(fourccString(CMFormatDescriptionGetMediaSubType(active.formatDescription)))'"
  + " \(dim.width)x\(dim.height), frame duration \(dev.activeVideoMinFrameDuration.seconds) s,"
  + " running \(session.isRunning)")

let timedOut = delegate.done.wait(timeout: .now() + timeout) == .timedOut
session.stopRunning()
delegate.lock.lock()
let d = delegate
var rate = 0.0
if let f = d.first, let l = d.last, d.count > 1 { rate = Double(d.count - 1) / l.timeIntervalSince(f) }
print(String(format: "frames %d/%d, %.1f fps, unstamped %d, dropped %d, bad gaps %d, stamps %@..%@",
             d.count, frames, rate, d.unstamped, d.dropped, d.badGaps,
             d.stamps.first.map { "\($0)" } ?? "-", d.stamps.last.map { "\($0)" } ?? "-"))
let ok = !timedOut && d.unstamped == 0 && d.badGaps == 0
print(ok ? "PASS" : "FAIL\(timedOut ? ": timed out after \(timeout) s" : "")")
exit(ok ? 0 : 1)
