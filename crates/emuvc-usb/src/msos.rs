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
/// dwWindowsVersion: Windows 8.1, the first with MS OS 2.0.
pub const WINDOWS_8_1: u32 = 0x0603_0000;

const SET_HEADER: u16 = 0;
const FEATURE_REG_PROPERTY: u16 = 4;
const REG_BINARY: u16 = 3;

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
}
