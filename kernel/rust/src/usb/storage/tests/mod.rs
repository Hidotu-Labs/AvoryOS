//! Host tests: the BOT engine, SCSI commands, and the device layer, run
//! against a scripted mock device and a fake disk.
#![allow(
    clippy::unwrap_used,
    clippy::expect_used,
    clippy::indexing_slicing,
    clippy::panic
)]

use core::cell::Cell;
use std::collections::VecDeque;
use std::vec::Vec;

use super::bot::{
    decode_csw, encode_cbw, Bot, BulkTransport, Completion, Csw, CswError, Dir, Outcome, Xfer,
    CBW_SIGNATURE, CSW_LEN, CSW_SIGNATURE,
};
use super::device::{
    quirk_flags, Bounce, Device, BOUNCE_LEN, QUIRK_MAX_SECTORS_64, QUIRK_NO_SYNC_CACHE,
};
use super::scsi::{self, needs_16, ScsiError, Sense};
use crate::usb::kernel::Clock;

mod bot_engine;
mod disk;

// --- Scripted mock device ---------------------------------------------------

type Responder = Box<dyn FnMut(&[u8]) -> Plan>;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Op {
    /// CBW accepted, with its opcode.
    Cbw(u8),
    DataIn,
    DataOut,
    Csw,
    ClearIn,
    ClearOut,
    /// (request type, request, index)
    Control(u8, u8, u16),
}

#[derive(Clone, Debug)]
enum CswStep {
    Status { status: u8, residue: u32 },
    Raw(Vec<u8>),
    Fault(Xfer),
}

/// What the device does for one command.
#[derive(Default)]
struct Plan {
    /// Bytes returned in the IN data phase.
    data: Vec<u8>,
    /// Fault injected into the next IN data phase.
    data_fault: Option<Xfer>,
    /// CSW answers, one per attempt.  Empty means Passed with residue 0.
    csw: VecDeque<CswStep>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Phase {
    Idle,
    Data,
    Status,
}

struct Mock {
    respond: Responder,
    plan: Plan,
    phase: Phase,
    tag: u32,
    data_in: bool,
    max_lun: Option<u8>,
    ops: Vec<Op>,
    cdbs: Vec<Vec<u8>>,
    written: Vec<u8>,
}

impl Mock {
    fn new(respond: Responder) -> Self {
        Self {
            respond,
            plan: Plan::default(),
            phase: Phase::Idle,
            tag: 0,
            data_in: false,
            max_lun: Some(0),
            ops: Vec::new(),
            cdbs: Vec::new(),
            written: Vec::new(),
        }
    }

    fn send_csw(&mut self, data: &mut [u8]) -> Result<usize, Xfer> {
        let step = self.plan.csw.pop_front().unwrap_or(CswStep::Status {
            status: 0,
            residue: 0,
        });
        let raw = match step {
            CswStep::Fault(x) => return Err(x),
            CswStep::Raw(v) => v,
            CswStep::Status { status, residue } => {
                let mut v = Vec::with_capacity(CSW_LEN);
                v.extend_from_slice(&CSW_SIGNATURE.to_le_bytes());
                v.extend_from_slice(&self.tag.to_le_bytes());
                v.extend_from_slice(&residue.to_le_bytes());
                v.push(status);
                v
            }
        };
        self.ops.push(Op::Csw);
        self.phase = Phase::Idle;
        let n = data.len().min(raw.len());
        data[..n].copy_from_slice(&raw[..n]);
        Ok(n)
    }
}

impl BulkTransport for Mock {
    fn bulk_out(&mut self, data: &[u8], _timeout_ms: u32) -> Result<(), Xfer> {
        match self.phase {
            Phase::Idle => {
                let tag = le32(data, 4);
                let tlen = le32(data, 8);
                let flags = data[12];
                let cb_len = usize::from(data[14]);
                let cdb = data[15..15 + cb_len].to_vec();
                self.ops.push(Op::Cbw(cdb[0]));
                self.cdbs.push(cdb.clone());
                self.plan = (self.respond)(&cdb);
                self.tag = tag;
                self.data_in = flags & 0x80 != 0;
                self.phase = if tlen == 0 {
                    Phase::Status
                } else {
                    Phase::Data
                };
                Ok(())
            }
            Phase::Data if !self.data_in => {
                self.ops.push(Op::DataOut);
                self.written.extend_from_slice(data);
                self.phase = Phase::Status;
                Ok(())
            }
            _ => Err(Xfer::Error),
        }
    }

    fn bulk_in(&mut self, data: &mut [u8], _timeout_ms: u32) -> Result<usize, Xfer> {
        match self.phase {
            Phase::Data if self.data_in => {
                self.ops.push(Op::DataIn);
                self.phase = Phase::Status;
                if let Some(f) = self.plan.data_fault.take() {
                    return Err(f);
                }
                let n = data.len().min(self.plan.data.len());
                data[..n].copy_from_slice(&self.plan.data[..n]);
                Ok(n)
            }
            Phase::Status => self.send_csw(data),
            _ => Err(Xfer::Error),
        }
    }

    fn clear_halt_in(&mut self) -> Result<(), Xfer> {
        self.ops.push(Op::ClearIn);
        Ok(())
    }

    fn clear_halt_out(&mut self) -> Result<(), Xfer> {
        self.ops.push(Op::ClearOut);
        Ok(())
    }

    fn control(
        &mut self,
        request_type: u8,
        request: u8,
        _value: u16,
        index: u16,
        data: &mut [u8],
    ) -> Result<usize, Xfer> {
        self.ops.push(Op::Control(request_type, request, index));
        match (request_type, request) {
            // Bulk-Only Mass Storage Reset: the device returns to command wait.
            (0x21, 0xFF) => {
                self.phase = Phase::Idle;
                Ok(0)
            }
            (0xA1, 0xFE) => match (self.max_lun, data.first_mut()) {
                (Some(v), Some(d)) => {
                    *d = v;
                    Ok(1)
                }
                (Some(_), None) => Ok(0),
                (None, _) => Err(Xfer::Stall),
            },
            _ => Ok(0),
        }
    }
}

fn le32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
}

fn ok_data(data: Vec<u8>) -> Plan {
    Plan {
        data,
        ..Plan::default()
    }
}

fn failed() -> Plan {
    let mut csw = VecDeque::new();
    csw.push_back(CswStep::Status {
        status: 1,
        residue: 0,
    });
    Plan {
        csw,
        ..Plan::default()
    }
}

/// A bot with a fixed plan for every command.
fn bot_with(respond: impl FnMut(&[u8]) -> Plan + 'static) -> Bot<Mock> {
    Bot::new(Mock::new(Box::new(respond)), 2)
}

const READ_CDB: [u8; 6] = [0x12, 0, 0, 0, 36, 0];

fn csw_bytes(tag: u32, residue: u32, status: u8) -> Vec<u8> {
    let mut v = Vec::new();
    v.extend_from_slice(&CSW_SIGNATURE.to_le_bytes());
    v.extend_from_slice(&tag.to_le_bytes());
    v.extend_from_slice(&residue.to_le_bytes());
    v.push(status);
    v
}

fn reset_ops() -> [Op; 3] {
    [Op::Control(0x21, 0xFF, 2), Op::ClearIn, Op::ClearOut]
}

struct FakeClock {
    now: Cell<u64>,
}

impl FakeClock {
    fn new() -> Self {
        Self { now: Cell::new(0) }
    }
}

impl Clock for FakeClock {
    fn now_ms(&self) -> u64 {
        self.now.get()
    }
    fn sleep_ms(&self, ms: u32) {
        self.now.set(self.now.get() + u64::from(ms));
    }
}
