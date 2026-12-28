//! CBW/CSW framing and the BOT engine.

use super::*;

// --- CBW / CSW framing ------------------------------------------------------

#[test]
fn cbw_layout_is_little_endian_and_pads_cdb() {
    let cdb = [0x28, 0, 1, 2, 3, 4, 5, 6, 7, 8];
    let cbw = encode_cbw(0x1122_3344, 0x200, Dir::In, 0, &cdb).unwrap();
    assert_eq!(&cbw[0..4], &[0x55, 0x53, 0x42, 0x43]);
    assert_eq!(&cbw[4..8], &[0x44, 0x33, 0x22, 0x11]);
    assert_eq!(&cbw[8..12], &[0x00, 0x02, 0x00, 0x00]);
    assert_eq!(cbw[12], 0x80);
    assert_eq!(cbw[13], 0);
    assert_eq!(cbw[14], 10);
    assert_eq!(&cbw[15..25], &cdb);
    assert!(cbw[25..].iter().all(|&b| b == 0));
}

#[test]
fn cbw_out_flag_and_cdb_bounds() {
    let cbw = encode_cbw(1, 0, Dir::Out, 0, &[0x35]).unwrap();
    assert_eq!(cbw[12], 0x00);
    assert!(encode_cbw(1, 0, Dir::None, 0, &[]).is_none());
    assert!(encode_cbw(1, 0, Dir::None, 0, &[0u8; 17]).is_none());
    assert!(encode_cbw(1, 0, Dir::None, 0, &[0u8; 16]).is_some());
}

#[test]
fn csw_validation_reports_each_defect() {
    let good = csw_bytes(7, 12, 0);
    assert_eq!(
        decode_csw(&good, 7),
        Ok(Csw {
            status: 0,
            residue: 12
        })
    );
    let mut bad_sig = good.clone();
    bad_sig[0] = 0;
    assert_eq!(decode_csw(&bad_sig, 7), Err(CswError::Signature));
    assert_eq!(decode_csw(&good, 8), Err(CswError::Tag));
    assert_eq!(decode_csw(&good[..12], 7), Err(CswError::Length));
    assert_eq!(decode_csw(&csw_bytes(7, 0, 3), 7), Err(CswError::Status(3)));
}

// --- BOT engine -------------------------------------------------------------

#[test]
fn passed_command_moves_data_then_reads_csw() {
    let mut bot = bot_with(|_| ok_data(vec![0xAA; 36]));
    let mut buf = [0u8; 36];
    let c = bot.command(&READ_CDB, Dir::In, &mut buf);
    assert_eq!(
        c,
        Completion {
            outcome: Outcome::Passed,
            residue: 0
        }
    );
    assert_eq!(buf, [0xAA; 36]);
    assert_eq!(
        bot.transport_mut().ops,
        vec![Op::Cbw(0x12), Op::DataIn, Op::Csw]
    );
}

#[test]
fn data_phase_stall_clears_halt_then_still_reads_csw() {
    let mut bot = bot_with(|_| Plan {
        data: vec![1; 36],
        data_fault: Some(Xfer::Stall),
        ..Plan::default()
    });
    let mut buf = [0u8; 36];
    let c = bot.command(&READ_CDB, Dir::In, &mut buf);
    assert_eq!(c.outcome, Outcome::Passed);
    assert_eq!(
        bot.transport_mut().ops,
        vec![Op::Cbw(0x12), Op::DataIn, Op::ClearIn, Op::Csw]
    );
    assert_eq!(bot.stats.stalls, 1);
    assert_eq!(bot.stats.resets, 0);
}

#[test]
fn csw_stall_is_retried_once() {
    let mut bot = bot_with(|_| {
        let mut csw = VecDeque::new();
        csw.push_back(CswStep::Fault(Xfer::Stall));
        Plan {
            csw,
            ..Plan::default()
        }
    });
    let mut buf = [0u8; 36];
    assert_eq!(
        bot.command(&READ_CDB, Dir::In, &mut buf).outcome,
        Outcome::Passed
    );
    assert_eq!(
        bot.transport_mut().ops,
        vec![Op::Cbw(0x12), Op::DataIn, Op::ClearIn, Op::Csw]
    );
}

#[test]
fn csw_stalling_twice_resets_and_reports_stall() {
    let mut bot = bot_with(|_| {
        let mut csw = VecDeque::new();
        csw.push_back(CswStep::Fault(Xfer::Stall));
        csw.push_back(CswStep::Fault(Xfer::Stall));
        Plan {
            csw,
            ..Plan::default()
        }
    });
    let mut buf = [0u8; 36];
    let c = bot.command(&READ_CDB, Dir::In, &mut buf);
    assert_eq!(c.outcome, Outcome::Stall);
    let mut expect = vec![Op::Cbw(0x12), Op::DataIn, Op::ClearIn];
    expect.extend_from_slice(&reset_ops());
    assert_eq!(bot.transport_mut().ops, expect);
}

#[test]
fn phase_error_runs_reset_sequence_in_order() {
    let mut bot = bot_with(|_| {
        let mut csw = VecDeque::new();
        csw.push_back(CswStep::Status {
            status: 2,
            residue: 0,
        });
        Plan {
            csw,
            ..Plan::default()
        }
    });
    let mut buf = [0u8; 36];
    let c = bot.command(&READ_CDB, Dir::In, &mut buf);
    assert_eq!(c.outcome, Outcome::PhaseError);
    assert_eq!(bot.stats.phase_errors, 1);
    assert_eq!(bot.stats.resets, 1);
    let mut expect = vec![Op::Cbw(0x12), Op::DataIn, Op::Csw];
    expect.extend_from_slice(&reset_ops());
    assert_eq!(bot.transport_mut().ops, expect);
}

#[test]
fn bad_csw_signature_tag_and_length_are_phase_errors() {
    let cases: [Vec<u8>; 3] = [
        {
            let mut v = csw_bytes(1, 0, 0);
            v[0] = 0xFF;
            v
        },
        csw_bytes(99, 0, 0),
        csw_bytes(1, 0, 0)[..12].to_vec(),
    ];
    for raw in cases {
        let mut bot = bot_with(move |_| {
            let mut csw = VecDeque::new();
            csw.push_back(CswStep::Raw(raw.clone()));
            Plan {
                csw,
                ..Plan::default()
            }
        });
        let mut buf = [0u8; 36];
        let c = bot.command(&READ_CDB, Dir::In, &mut buf);
        assert_eq!(c.outcome, Outcome::PhaseError);
        assert_eq!(bot.stats.resets, 1);
    }
}

#[test]
fn residue_beyond_request_is_phase_error_unless_quirked() {
    let plan = || {
        let mut csw = VecDeque::new();
        csw.push_back(CswStep::Status {
            status: 0,
            residue: 600,
        });
        Plan {
            csw,
            ..Plan::default()
        }
    };
    let mut strict = bot_with(move |_| plan());
    let mut buf = [0u8; 512];
    assert_eq!(
        strict.command(&READ_CDB, Dir::In, &mut buf).outcome,
        Outcome::PhaseError
    );

    let mut lenient = bot_with(move |_| plan());
    lenient.ignore_residue = true;
    let c = lenient.command(&READ_CDB, Dir::In, &mut buf);
    assert_eq!(c.outcome, Outcome::Passed);
    assert_eq!(c.residue, 600);
}

#[test]
fn data_timeout_recovers_and_reports_timeout() {
    let mut bot = bot_with(|_| Plan {
        data: vec![0; 36],
        data_fault: Some(Xfer::Timeout),
        ..Plan::default()
    });
    let mut buf = [0u8; 36];
    assert_eq!(
        bot.command(&READ_CDB, Dir::In, &mut buf).outcome,
        Outcome::Timeout
    );
    assert_eq!(bot.stats.timeouts, 1);
    let mut expect = vec![Op::Cbw(0x12), Op::DataIn];
    expect.extend_from_slice(&reset_ops());
    assert_eq!(bot.transport_mut().ops, expect);
}

#[test]
fn removal_is_reported_without_recovery() {
    let mut bot = bot_with(|_| {
        let mut csw = VecDeque::new();
        csw.push_back(CswStep::Fault(Xfer::Gone));
        Plan {
            csw,
            ..Plan::default()
        }
    });
    let mut buf = [0u8; 36];
    assert_eq!(
        bot.command(&READ_CDB, Dir::In, &mut buf).outcome,
        Outcome::Gone
    );
    assert_eq!(bot.stats.resets, 0);
    assert_eq!(bot.transport_mut().ops, vec![Op::Cbw(0x12), Op::DataIn]);
}

#[test]
fn failed_status_requests_sense_and_records_it() {
    // TEST UNIT READY fails; REQUEST SENSE answers NOT READY / becoming ready.
    let mut bot = bot_with(|cdb| {
        if cdb[0] == 0x00 {
            failed()
        } else {
            let mut d = vec![0u8; 18];
            d[0] = 0x70;
            d[2] = 0x02;
            d[12] = 0x04;
            d[13] = 0x01;
            ok_data(d)
        }
    });
    let clock = FakeClock::new();
    let err = scsi::test_unit_ready(&mut bot, &clock);
    assert_eq!(
        err,
        Err(ScsiError::Check(Sense {
            key: 2,
            asc: 0x04,
            ascq: 0x01
        }))
    );
    assert_eq!(bot.transport_mut().cdbs[1][0], 0x03);
    assert_eq!(
        bot.stats.last_sense,
        Some(Sense {
            key: 2,
            asc: 0x04,
            ascq: 0x01
        })
    );
}

#[test]
fn sense_decodes_fixed_format_only() {
    let mut d = [0u8; 18];
    d[0] = 0x70;
    d[2] = 0x25; // ILI bit set, key 5
    d[12] = 0x20;
    d[13] = 0x00;
    assert_eq!(
        Sense::decode(&d),
        Some(Sense {
            key: 5,
            asc: 0x20,
            ascq: 0
        })
    );
    d[0] = 0x72;
    assert_eq!(Sense::decode(&d), None);
}
