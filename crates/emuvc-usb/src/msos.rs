//! Microsoft OS 2.0 descriptors: what Windows asks a device for when its BOS carries the
//! MS OS 2.0 platform capability.
//!
//! Windows reads the descriptor set with a vendor request (bmRequestType 0xc0, bRequest the
//! capability's vendor code, wIndex 7) during enumeration, and fails the device (Code 10) when
//! it stalls. Linux never asks, so a model can copy a real BOS without the set. The set carries
//! feature descriptors: a compatible ID (WINUSB binds WinUSB without an INF) and registry
//! properties.

/// PlatformCapabilityUUID of MS OS 2.0, D8DD60DF-4589-4CC7-9CD2-659D9E648A9F, as sent.
pub const PLATFORM_UUID: [u8; 16] = [
    0xdf, 0x60, 0xdd, 0xd8, 0x89, 0x45, 0xc7, 0x4c, 0x9c, 0xd2, 0x65, 0x9d, 0x9e, 0x64, 0x8a, 0x9f,
];
/// wIndex of the request for the descriptor set (MS_OS_20_DESCRIPTOR_INDEX).
pub const DESCRIPTOR_INDEX: u16 = 7;
/// bMS_VendorCode of the capability [`crate::CompositeDevice::use_winusb`] adds.
pub const WINUSB_VENDOR_CODE: u8 = 0x20;
/// dwWindowsVersion: Windows 8.1, the first with MS OS 2.0.
pub const WINDOWS_8_1: u32 = 0x0603_0000;

const SET_HEADER: u16 = 0;
const SUBSET_HEADER_CONFIGURATION: u16 = 1;
const SUBSET_HEADER_FUNCTION: u16 = 2;
const FEATURE_COMPATIBLE_ID: u16 = 3;
const FEATURE_REG_PROPERTY: u16 = 4;
const REG_BINARY: u16 = 3;
const REG_MULTI_SZ: u16 = 7;

/// The MS OS 2.0 platform capability of a BOS descriptor.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Capability {
    pub windows_version: u32,
    /// wMSOSDescriptorSetTotalLength.
    pub total_length: u16,
    /// bMS_VendorCode: bRequest of the descriptor set request.
    pub vendor_code: u8,
}

/// Finds the MS OS 2.0 platform capability in a BOS descriptor (its first descriptor set).
pub fn capability(bos: &[u8]) -> Option<Capability> {
    let total = (u16::from_le_bytes([*bos.get(2)?, *bos.get(3)?]) as usize).min(bos.len());
    let mut i = *bos.first()? as usize;
    while i + 2 <= total {
        let len = bos[i] as usize;
        if len < 3 || i + len > total {
            return None;
        }
        let d = &bos[i..i + len];
        // DEVICE_CAPABILITY, PLATFORM, bReserved, UUID, then the first descriptor set information.
        if d[1] == 0x10 && d[2] == 0x05 && len >= 28 && d[4..20] == PLATFORM_UUID {
            return Some(Capability {
                windows_version: u32::from_le_bytes([d[20], d[21], d[22], d[23]]),
                total_length: u16::from_le_bytes([d[24], d[25]]),
                vendor_code: d[26],
            });
        }
        i += len;
    }
    None
}

/// The platform capability descriptor (28 bytes) for a descriptor set of `total_length` bytes.
pub fn capability_descriptor(total_length: u16, vendor_code: u8) -> Vec<u8> {
    let mut d = vec![28, 0x10, 0x05, 0];
    d.extend_from_slice(&PLATFORM_UUID);
    d.extend_from_slice(&WINDOWS_8_1.to_le_bytes());
    d.extend_from_slice(&total_length.to_le_bytes());
    d.extend_from_slice(&[vendor_code, 0]);
    d
}

fn set_header(total: usize) -> Vec<u8> {
    let mut d = Vec::with_capacity(total);
    d.extend_from_slice(&10u16.to_le_bytes());
    d.extend_from_slice(&SET_HEADER.to_le_bytes());
    d.extend_from_slice(&WINDOWS_8_1.to_le_bytes());
    d.extend_from_slice(&(total as u16).to_le_bytes());
    d
}

fn utf16z(s: &str) -> Vec<u8> {
    s.encode_utf16()
        .chain([0])
        .flat_map(|c| c.to_le_bytes())
        .collect()
}

fn reg_property(kind: u16, name: &str, data: &[u8]) -> Vec<u8> {
    let name = utf16z(name);
    let len = 10 + name.len() + data.len();
    let mut d = Vec::with_capacity(len);
    d.extend_from_slice(&(len as u16).to_le_bytes());
    d.extend_from_slice(&FEATURE_REG_PROPERTY.to_le_bytes());
    d.extend_from_slice(&kind.to_le_bytes());
    d.extend_from_slice(&(name.len() as u16).to_le_bytes());
    d.extend_from_slice(&name);
    d.extend_from_slice(&(data.len() as u16).to_le_bytes());
    d.extend_from_slice(data);
    d
}

const PLACEHOLDER_NAME: &str = "EmuvcPlaceholder";

/// A descriptor set of exactly `total` bytes that changes nothing: the header and, past 10
/// bytes, one device-level REG_BINARY property of zeros sized to fill the rest. For a device
/// whose BOS advertises a set the model does not have. `None` when no valid set has that size.
pub fn placeholder_set(total: u16) -> Option<Vec<u8>> {
    let total = total as usize;
    let fixed = 10 + utf16z(PLACEHOLDER_NAME).len();
    let mut d = set_header(total);
    match total {
        10 => {}
        t if t >= 10 + fixed => d.extend(reg_property(
            REG_BINARY,
            PLACEHOLDER_NAME,
            &vec![0; t - 10 - fixed],
        )),
        _ => return None,
    }
    Some(d)
}

/// Replaces the MS OS 2.0 platform capability of a BOS descriptor with `cap`, or appends it,
/// and updates wTotalLength and bNumDeviceCaps.
pub fn replace_capability(bos: &mut Vec<u8>, cap: &[u8]) {
    let mut out = bos[..5.min(bos.len())].to_vec();
    out.resize(5, 0);
    let mut caps = 0u8;
    let mut i = 5;
    while i + 2 <= bos.len() && bos[i] >= 3 && i + bos[i] as usize <= bos.len() {
        let d = &bos[i..i + bos[i] as usize];
        let ms = d[1] == 0x10 && d[2] == 0x05 && d.len() >= 20 && d[4..20] == PLATFORM_UUID;
        if !ms {
            out.extend_from_slice(d);
            caps += 1;
        }
        i += d.len();
    }
    out.extend_from_slice(cap);
    out[0] = 5;
    out[1] = 0x0f;
    let total = out.len() as u16;
    out[2..4].copy_from_slice(&total.to_le_bytes());
    out[4] = caps + 1;
    *bos = out;
}

fn compatible_id_winusb() -> Vec<u8> {
    let mut compat = Vec::with_capacity(20);
    compat.extend_from_slice(&20u16.to_le_bytes());
    compat.extend_from_slice(&FEATURE_COMPATIBLE_ID.to_le_bytes());
    compat.extend_from_slice(b"WINUSB\0\0");
    compat.extend_from_slice(&[0; 8]);
    compat
}

fn interface_guids(guid: &str) -> Vec<u8> {
    let mut guids = utf16z(guid);
    guids.extend_from_slice(&[0, 0]); // REG_MULTI_SZ: an empty string ends the list
    reg_property(REG_MULTI_SZ, "DeviceInterfaceGUIDs", &guids)
}

/// A descriptor set binding WinUSB to a whole (single-interface) device.
pub fn winusb_device_set(guid: &str) -> Vec<u8> {
    let compat = compatible_id_winusb();
    let prop = interface_guids(guid);
    let mut d = set_header(10 + compat.len() + prop.len());
    d.extend(compat);
    d.extend(prop);
    d
}

/// A descriptor set binding WinUSB to the functions starting at `first_interfaces` of the
/// first configuration, each with its own DeviceInterfaceGUIDs (from `guid`, given the
/// interface number) so that libusb finds them.
pub fn winusb_set(first_interfaces: &[u8], guid: impl Fn(u8) -> String) -> Vec<u8> {
    let mut functions = Vec::new();
    for &iface in first_interfaces {
        let compat = compatible_id_winusb();
        let prop = interface_guids(&guid(iface));
        let len = 8 + compat.len() + prop.len();
        functions.extend_from_slice(&8u16.to_le_bytes());
        functions.extend_from_slice(&SUBSET_HEADER_FUNCTION.to_le_bytes());
        functions.extend_from_slice(&[iface, 0]);
        functions.extend_from_slice(&(len as u16).to_le_bytes());
        functions.extend(compat);
        functions.extend(prop);
    }
    let config_len = 8 + functions.len();
    let total = 10 + config_len;
    let mut d = set_header(total);
    d.extend_from_slice(&8u16.to_le_bytes());
    d.extend_from_slice(&SUBSET_HEADER_CONFIGURATION.to_le_bytes());
    d.extend_from_slice(&[0, 0]); // bConfigurationValue: the index of the configuration
    d.extend_from_slice(&(config_len as u16).to_le_bytes());
    d.extend(functions);
    d
}

#[cfg(test)]
mod tests {
    use super::*;

    // The Luxvisions 30c9:0052's BOS.
    const BOS: [u8; 41] = [
        0x05, 0x0f, 0x29, 0x00, 0x02, //
        0x1c, 0x10, 0x05, 0x00, 0xdf, 0x60, 0xdd, 0xd8, 0x89, 0x45, 0xc7, 0x4c, 0x9c, 0xd2, 0x65,
        0x9d, 0x9e, 0x64, 0x8a, 0x9f, 0x00, 0x00, 0x03, 0x06, 0xe0, 0x04, 0x01, 0x00, //
        0x08, 0x10, 0x11, 0x01, 0x03, 0x00, 0x00, 0x00,
    ];

    #[test]
    fn finds_the_capability() {
        let c = capability(&BOS).unwrap();
        assert_eq!(c.windows_version, WINDOWS_8_1);
        assert_eq!(c.total_length, 1248);
        assert_eq!(c.vendor_code, 1);
        assert_eq!(capability(&BOS[..5]), None);
        assert_eq!(capability_descriptor(1248, 1), BOS[5..33]);
    }

    #[test]
    fn placeholder_has_the_advertised_length() {
        for n in [10u16, 54, 1248] {
            let s = placeholder_set(n).unwrap();
            assert_eq!(s.len(), n as usize);
            assert_eq!(u16::from_le_bytes([s[8], s[9]]), n);
            if n > 10 {
                assert_eq!(u16::from_le_bytes([s[10], s[11]]) as usize, n as usize - 10);
            }
        }
        assert_eq!(placeholder_set(20), None);
        assert_eq!(placeholder_set(9), None);
    }

    #[test]
    fn replaces_the_capability() {
        let mut bos = BOS.to_vec();
        replace_capability(&mut bos, &capability_descriptor(200, 0x20));
        assert_eq!(bos.len(), 41);
        assert_eq!(bos[4], 2);
        let c = capability(&bos).unwrap();
        assert_eq!((c.total_length, c.vendor_code), (200, 0x20));
        assert_eq!(&bos[5..13], &BOS[33..41]); // the firmware status capability stays
        let mut empty = vec![5, 0x0f, 5, 0, 0];
        replace_capability(&mut empty, &capability_descriptor(10, 1));
        assert_eq!((empty.len(), empty[2], empty[4]), (33, 33, 1));
        let s = winusb_device_set("{x}");
        assert_eq!(u16::from_le_bytes([s[8], s[9]]) as usize, s.len());
    }

    #[test]
    fn winusb_lengths_add_up() {
        let s = winusb_set(&[0, 2], |i| {
            format!("{{00000000-0000-0000-0000-0000000000{i:02x}}}")
        });
        assert_eq!(u16::from_le_bytes([s[8], s[9]]) as usize, s.len());
        // Configuration subset covers the rest; first function subset starts at interface 0.
        assert_eq!(u16::from_le_bytes([s[16], s[17]]) as usize, s.len() - 10);
        assert_eq!(s[22], 0);
        let f0 = u16::from_le_bytes([s[24], s[25]]) as usize;
        assert_eq!(s[18 + f0 + 4], 2);
        assert_eq!(&s[30..36], b"WINUSB");
    }
}
