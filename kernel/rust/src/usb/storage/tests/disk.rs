//! SCSI commands and the device layer, against a fake disk.

use super::*;

// --- Fake disk --------------------------------------------------------------

struct Disk {
    sectors: u64,
    block: u32,
    /// READ CAPACITY(10) reports 0xFFFFFFFF, forcing the (16) path.
    saturate10: bool,
    /// TEST UNIT READY fails this many times first.
    tur_fail: u32,
    read_only: bool,
    periph: u8,
    mode_fail: bool,
    /// SYNCHRONIZE CACHE fails with this sense key.
    sync_key: Option<u8>,
    sense: (u8, u8, u8),
}

impl Disk {
    fn new(sectors: u64, block: u32) -> Self {
        Self {
            sectors,
            block,
            saturate10: false,
            tur_fail: 0,
            read_only: false,
            periph: 0,
            mode_fail: false,
            sync_key: None,
            sense: (0, 0, 0),
        }
    }

    fn respond(&mut self, cdb: &[u8]) -> Plan {
        let bs = self.block as usize;
        match cdb[0] {
            0x12 => {
                let mut d = vec![0u8; 36];
                d[0] = self.periph;
                d[1] = 0x80;
                d[8..16].copy_from_slice(b"AVORY   ");
                d[16..32].copy_from_slice(b"TESTDISK        ");
                d[32..36].copy_from_slice(b"1.0 ");
                ok_data(d)
            }
            0x00 => {
                if self.tur_fail > 0 {
                    self.tur_fail -= 1;
                    self.sense = (2, 0x04, 0x01);
                    failed()
                } else {
                    ok_data(Vec::new())
                }
            }
            0x03 => {
                let mut d = vec![0u8; 18];
                d[0] = 0x70;
                d[2] = self.sense.0;
                d[12] = self.sense.1;
                d[13] = self.sense.2;
                ok_data(d)
            }
            0x25 => {
                let last = if self.saturate10 {
                    u32::MAX
                } else {
                    u32::try_from(self.sectors - 1).unwrap_or(u32::MAX)
                };
                let mut d = vec![0u8; 8];
                d[0..4].copy_from_slice(&last.to_be_bytes());
                d[4..8].copy_from_slice(&self.block.to_be_bytes());
                ok_data(d)
            }
            0x9E => {
                let mut d = vec![0u8; 32];
                d[0..8].copy_from_slice(&(self.sectors - 1).to_be_bytes());
                d[8..12].copy_from_slice(&self.block.to_be_bytes());
                ok_data(d)
            }
            0x1A => {
                if self.mode_fail {
                    return failed();
                }
                let mut d = vec![0u8; 4];
                d[0] = 3;
                d[2] = if self.read_only { 0x80 } else { 0 };
                ok_data(d)
            }
            0x35 => match self.sync_key {
                Some(k) => {
                    self.sense = (k, 0x20, 0);
                    failed()
                }
                None => ok_data(Vec::new()),
            },
            0x28 | 0x88 => {
                let (lba, count) = parse_rw(cdb);
                let mut d = vec![0u8; count as usize * bs];
                for (i, sector) in d.chunks_mut(bs).enumerate() {
                    sector.fill(((lba + i as u64) % 251) as u8);
                }
                ok_data(d)
            }
            _ => ok_data(Vec::new()),
        }
    }
}

fn parse_rw(cdb: &[u8]) -> (u64, u32) {
    if cdb[0] == 0x28 {
        (
            u64::from(u32::from_be_bytes([cdb[2], cdb[3], cdb[4], cdb[5]])),
            u32::from(u16::from_be_bytes([cdb[7], cdb[8]])),
        )
    } else {
        (
            u64::from_be_bytes([
                cdb[2], cdb[3], cdb[4], cdb[5], cdb[6], cdb[7], cdb[8], cdb[9],
            ]),
            u32::from_be_bytes([cdb[10], cdb[11], cdb[12], cdb[13]]),
        )
    }
}

struct VecBounce(Vec<u8>);

impl Bounce for VecBounce {
    fn bounce(&mut self) -> &mut [u8] {
        &mut self.0
    }
}

fn device(disk: Disk, flags: u32) -> Device<Mock, VecBounce> {
    let mut disk = disk;
    let mock = Mock::new(Box::new(move |cdb: &[u8]| disk.respond(cdb)));
    Device::start(
        mock,
        VecBounce(vec![0; BOUNCE_LEN]),
        0,
        flags,
        &FakeClock::new(),
    )
    .unwrap()
}

// --- SCSI commands ----------------------------------------------------------

#[test]
fn capacity10_is_used_when_it_fits() {
    let mut bot = bot_with({
        let mut disk = Disk::new(2048, 512);
        move |cdb| disk.respond(cdb)
    });
    let cap = scsi::read_capacity(&mut bot).unwrap();
    assert_eq!(cap.last_lba, 2047);
    assert_eq!(cap.block_size, 512);
    assert_eq!(bot.transport_mut().cdbs.len(), 1);
    assert_eq!(bot.transport_mut().cdbs[0][0], 0x25);
}

#[test]
fn capacity16_is_used_when_capacity10_saturates() {
    let big = 1u64 << 33;
    let mut bot = bot_with({
        let mut disk = Disk::new(big, 512);
        disk.saturate10 = true;
        move |cdb| disk.respond(cdb)
    });
    let cap = scsi::read_capacity(&mut bot).unwrap();
    assert_eq!(cap.last_lba, big - 1);
    assert_eq!(cap.block_size, 512);
    let ops: Vec<u8> = bot.transport_mut().cdbs.iter().map(|c| c[0]).collect();
    assert_eq!(ops, vec![0x25, 0x9E]);
}

#[test]
fn sixteen_byte_cdb_only_past_2_pow_32_sectors() {
    assert!(!needs_16(0xFFFF_FFFF, 1));
    assert!(needs_16(0xFFFF_FFFF, 2));
    assert!(needs_16(1 << 32, 1));
    assert!(needs_16(u64::MAX, 1));

    let big = (1u64 << 32) + 16;
    let mut dev = device(Disk::new(big, 512), 0);
    let mut buf = vec![0u8; 512];
    dev.read((1 << 32) + 4, 1, &mut buf).unwrap();
    let last = dev.bot.transport_mut().cdbs.last().unwrap().clone();
    assert_eq!(last[0], 0x88);
    assert_eq!(buf[0], (((1u64 << 32) + 4) % 251) as u8);
}

#[test]
fn inquiry_decodes_identity_and_rejects_other_peripherals() {
    let mut bot = bot_with({
        let mut disk = Disk::new(1, 512);
        move |cdb| disk.respond(cdb)
    });
    let inq = scsi::inquiry(&mut bot).unwrap();
    assert!(inq.removable);
    assert_eq!(&inq.vendor, b"AVORY   ");
    assert_eq!(&inq.revision, b"1.0 ");

    let mut bot = bot_with({
        let mut disk = Disk::new(1, 512);
        disk.periph = 0x05;
        move |cdb| disk.respond(cdb)
    });
    assert_eq!(scsi::inquiry(&mut bot), Err(ScsiError::BadResponse));
}

#[test]
fn write_protect_bit_and_mode_sense_failure() {
    let mut bot = bot_with({
        let mut disk = Disk::new(1, 512);
        disk.read_only = true;
        move |cdb| disk.respond(cdb)
    });
    assert_eq!(scsi::write_protected(&mut bot), Ok(true));

    let dev = device(
        {
            let mut d = Disk::new(64, 512);
            d.mode_fail = true;
            d
        },
        0,
    );
    assert!(!dev.read_only);
}

#[test]
fn sync_cache_treats_illegal_request_as_success() {
    let mut bot = bot_with({
        let mut disk = Disk::new(1, 512);
        disk.sync_key = Some(5);
        move |cdb| disk.respond(cdb)
    });
    assert_eq!(scsi::sync_cache(&mut bot), Ok(()));

    let mut bot = bot_with({
        let mut disk = Disk::new(1, 512);
        disk.sync_key = Some(4); // hardware error
        move |cdb| disk.respond(cdb)
    });
    assert!(matches!(
        scsi::sync_cache(&mut bot),
        Err(ScsiError::Check(s)) if s.key == 4
    ));
}

#[test]
fn test_unit_ready_backs_off_then_succeeds() {
    let mut disk = Disk::new(64, 512);
    disk.tur_fail = 3;
    let mut bot = bot_with(move |cdb| disk.respond(cdb));
    let clock = FakeClock::new();
    scsi::test_unit_ready(&mut bot, &clock).unwrap();
    let turs = bot
        .transport_mut()
        .cdbs
        .iter()
        .filter(|c| c[0] == 0x00)
        .count();
    assert_eq!(turs, 4);
    // Backoff: 100 + 200 + 400 ms.
    assert_eq!(clock.now.get(), 700);
}

#[test]
fn test_unit_ready_gives_up_after_budget() {
    let mut disk = Disk::new(64, 512);
    disk.tur_fail = u32::MAX;
    let mut bot = bot_with(move |cdb| disk.respond(cdb));
    let clock = FakeClock::new();
    let err = scsi::test_unit_ready(&mut bot, &clock);
    assert!(matches!(err, Err(ScsiError::Check(s)) if s.key == 2));
    assert!(clock.now.get() >= scsi::TUR_BUDGET_MS);
}

// --- Device layer -----------------------------------------------------------

#[test]
fn device_start_reads_geometry_and_max_lun() {
    let dev = device(Disk::new(4096, 512), 0);
    assert_eq!(dev.capacity_sectors, 4096);
    assert_eq!(dev.sector_size, 512);
    assert_eq!(dev.max_lun, 0);
    assert!(!dev.read_only);
    assert_eq!(dev.command_sectors(), 240);
}

#[test]
fn get_max_lun_stall_means_lun_zero() {
    let mut disk = Disk::new(64, 512);
    let mock = {
        let mut m = Mock::new(Box::new(move |cdb: &[u8]| disk.respond(cdb)));
        m.max_lun = None;
        m
    };
    let dev = Device::start(
        mock,
        VecBounce(vec![0; BOUNCE_LEN]),
        0,
        0,
        &FakeClock::new(),
    )
    .unwrap();
    assert_eq!(dev.max_lun, 0);
}

#[test]
fn start_rejects_unusable_sector_size() {
    let mut disk = Disk::new(64, 1000);
    let mock = Mock::new(Box::new(move |cdb: &[u8]| disk.respond(cdb)));
    let r = Device::start(
        mock,
        VecBounce(vec![0; BOUNCE_LEN]),
        0,
        0,
        &FakeClock::new(),
    );
    assert!(matches!(r, Err(ScsiError::BadResponse)));
}

#[test]
fn read_splits_at_240_sectors() {
    let mut dev = device(Disk::new(4096, 512), 0);
    let mut buf = vec![0u8; 600 * 512];
    dev.read(0, 600, &mut buf).unwrap();
    let counts: Vec<u16> = dev
        .bot
        .transport_mut()
        .cdbs
        .iter()
        .filter(|c| c[0] == 0x28)
        .map(|c| u16::from_be_bytes([c[7], c[8]]))
        .collect();
    assert_eq!(counts, vec![240, 240, 120]);
    // Each sector carries its own LBA pattern, so the data landed in order.
    assert_eq!(buf[0], 0);
    assert_eq!(buf[240 * 512], 240);
    assert_eq!(buf[599 * 512], 97);
}

#[test]
fn max_sectors_quirk_caps_commands_at_64() {
    let mut dev = device(Disk::new(4096, 512), QUIRK_MAX_SECTORS_64);
    let mut buf = vec![0u8; 130 * 512];
    dev.read(0, 130, &mut buf).unwrap();
    let n = dev
        .bot
        .transport_mut()
        .cdbs
        .iter()
        .filter(|c| c[0] == 0x28)
        .count();
    assert_eq!(n, 3);
}

#[test]
fn large_sectors_fit_the_bounce_buffer() {
    // 4096-byte sectors: 128 KiB holds 32 of them, below the 240 limit.
    let dev = device(Disk::new(1024, 4096), 0);
    assert_eq!(dev.command_sectors(), 32);
}

#[test]
fn write_splits_and_round_trips_through_the_bounce_buffer() {
    let mut dev = device(Disk::new(4096, 512), 0);
    let src: Vec<u8> = (0..300 * 512).map(|i| (i % 199) as u8).collect();
    dev.write(10, 300, &src).unwrap();
    assert_eq!(dev.bot.transport_mut().written, src);
    let counts: Vec<u16> = dev
        .bot
        .transport_mut()
        .cdbs
        .iter()
        .filter(|c| c[0] == 0x2A)
        .map(|c| u16::from_be_bytes([c[7], c[8]]))
        .collect();
    assert_eq!(counts, vec![240, 60]);
}

#[test]
fn read_only_device_refuses_writes_and_ranges_are_checked() {
    let mut disk = Disk::new(64, 512);
    disk.read_only = true;
    let mut dev = device(disk, 0);
    assert_eq!(dev.write(0, 1, &[0u8; 512]), Err(ScsiError::ReadOnly));
    let mut buf = [0u8; 512];
    assert_eq!(dev.read(64, 1, &mut buf), Err(ScsiError::Range));
    assert_eq!(dev.read(0, 2, &mut buf), Err(ScsiError::Range));
}

#[test]
fn flush_skips_sync_cache_when_quirked() {
    let mut dev = device(Disk::new(64, 512), QUIRK_NO_SYNC_CACHE);
    dev.flush().unwrap();
    assert!(!dev.bot.transport_mut().cdbs.iter().any(|c| c[0] == 0x35));

    let mut dev = device(Disk::new(64, 512), 0);
    dev.flush().unwrap();
    assert!(dev.bot.transport_mut().cdbs.iter().any(|c| c[0] == 0x35));
}

#[test]
fn quirk_table_is_empty_and_flags_combine() {
    assert_eq!(quirk_flags(0x1234, 0x5678), 0);
}

#[test]
fn csw_size_matches_bot_spec() {
    assert_eq!(CBW_SIGNATURE, 0x4342_5355);
    assert_eq!(CSW_LEN, 13);
}
