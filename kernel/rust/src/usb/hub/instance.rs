//! The kernel instance: the static hub table and the worker that services it.

use super::*;

/// [`HubHost`] for a real device, backed by the C core through the shim.
pub struct CoreHost {
    dev: Handle,
}

impl HubHost for CoreHost {
    fn device_descriptor(&self, out: &mut [u8]) -> usize {
        KernelUsb::new(self.dev).device_descriptor(out)
    }

    fn is_super_speed(&self) -> bool {
        matches!(
            kernel::device_speed(self.dev),
            SPEED_SUPER | SPEED_SUPER_PLUS
        )
    }

    fn depth(&self) -> u8 {
        kernel::device_depth(self.dev)
    }

    fn configure(&mut self, nports: u8, multi_tt: bool, think: u8) -> bool {
        kernel::hub_configure(self.dev, nports, multi_tt, think)
    }

    fn child_discovered(&mut self, port: u8, speed: Speed) -> bool {
        kernel::hub_child_discovered(self.dev, port, speed.c_value())
    }

    fn child_removed(&mut self, port: u8) {
        kernel::hub_child_removed(self.dev, port);
    }
}

type HubRun = Hub<KernelUsb, CoreHost, KernelClock>;

const FREE: u8 = 0;
/// Probe is filling in the slot.  Not yet visible to the worker.
const CLAIMED: u8 = 1;
const PENDING: u8 = 2;
const ACTIVE: u8 = 3;
const REMOVING: u8 = 4;

fn state_name(state: u8) -> &'static str {
    match state {
        FREE => "free",
        CLAIMED => "claimed",
        PENDING => "pending",
        ACTIVE => "active",
        REMOVING => "removing",
        _ => "?",
    }
}

fn phase_code(phase: Phase) -> u8 {
    match phase {
        Phase::Empty => 0,
        Phase::Debounce { .. } => 1,
        Phase::Reset { .. } => 2,
        Phase::Recovery { .. } => 3,
        Phase::Attached(_) => 4,
        Phase::Faulted { .. } => 5,
        Phase::Failed => 6,
    }
}

fn phase_name(code: u8) -> &'static str {
    match code {
        0 => "empty",
        1 => "debounce",
        2 => "reset",
        3 => "recovery",
        4 => "attached",
        5 => "faulted",
        6 => "failed",
        _ => "?",
    }
}

/// Per-port diagnostics, published by the worker and read by /proc/usb.
struct PortDiag {
    phase: AtomicU8,
    /// raw status << 16 | raw change.
    raw: AtomicU32,
    resets: AtomicU32,
    reset_failures: AtomicU32,
    debounce_failures: AtomicU32,
    over_current: AtomicU32,
    attached: AtomicU32,
    attach_failures: AtomicU32,
}

impl PortDiag {
    const fn new() -> Self {
        Self {
            phase: AtomicU8::new(0),
            raw: AtomicU32::new(0),
            resets: AtomicU32::new(0),
            reset_failures: AtomicU32::new(0),
            debounce_failures: AtomicU32::new(0),
            over_current: AtomicU32::new(0),
            attached: AtomicU32::new(0),
            attach_failures: AtomicU32::new(0),
        }
    }

    fn publish(&self, m: &PortMachine) {
        let c = m.counters;
        self.phase
            .store(phase_code(m.phase()), Ordering::Relaxed);
        self.raw.store(
            (u32::from(m.raw_status) << 16) | u32::from(m.raw_change),
            Ordering::Relaxed,
        );
        self.resets.store(c.resets, Ordering::Relaxed);
        self.reset_failures.store(c.reset_failures, Ordering::Relaxed);
        self.debounce_failures
            .store(c.debounce_failures, Ordering::Relaxed);
        self.over_current.store(c.over_current, Ordering::Relaxed);
        self.attached.store(c.attached, Ordering::Relaxed);
        self.attach_failures
            .store(c.attach_failures, Ordering::Relaxed);
    }
}

struct Slot {
    state: AtomicU8,
    dev: AtomicPtr<c_void>,
    pipe: AtomicPtr<c_void>,
    nports: AtomicU8,
    ss: AtomicBool,
    reports: AtomicU32,
    control_errors: AtomicU32,
    attach_refused: AtomicU32,
    ports: [PortDiag; MAX_PORTS],
}

impl Slot {
    const fn new() -> Self {
        Self {
            state: AtomicU8::new(FREE),
            dev: AtomicPtr::new(ptr::null_mut()),
            pipe: AtomicPtr::new(ptr::null_mut()),
            nports: AtomicU8::new(0),
            ss: AtomicBool::new(false),
            reports: AtomicU32::new(0),
            control_errors: AtomicU32::new(0),
            attach_refused: AtomicU32::new(0),
            ports: [const { PortDiag::new() }; MAX_PORTS],
        }
    }

    fn publish(&self, hub: &HubRun) {
        self.reports.store(hub.stats.reports, Ordering::Relaxed);
        self.control_errors
            .store(hub.stats.control_errors, Ordering::Relaxed);
        self.attach_refused
            .store(hub.stats.attach_refused, Ordering::Relaxed);
        for (pd, m) in self.ports.iter().zip(hub.ports()) {
            pd.publish(m);
        }
    }
}

static SLOTS: [Slot; MAX_HUBS] = [const { Slot::new() }; MAX_HUBS];

/// Hub instances.  Owned by the worker thread alone.
static RUNS: WorkerCell<[Option<HubRun>; MAX_HUBS]> = WorkerCell::new([const { None }; MAX_HUBS]);

static WORKER_STARTED: AtomicBool = AtomicBool::new(false);

/// Start the worker thread once.  Called from usb_init, before any hub can be
/// discovered.
pub fn start_worker() {
    if WORKER_STARTED.swap(true, Ordering::AcqRel) {
        return;
    }
    if kernel::spawn_kernel_thread(hub_worker).is_err() {
        WORKER_STARTED.store(false, Ordering::Release);
        crate::klog!("usb hub: worker thread spawn failed\n");
    }
}

/// Record a newly enumerated hub.  Never blocks.
pub fn probe(dev: Handle) {
    if dev.is_null() {
        return;
    }
    for slot in SLOTS.iter() {
        if slot
            .state
            .compare_exchange(FREE, CLAIMED, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            slot.dev.store(dev, Ordering::Release);
            slot.pipe.store(ptr::null_mut(), Ordering::Release);
            slot.nports.store(0, Ordering::Relaxed);
            slot.state.store(PENDING, Ordering::Release);
            return;
        }
    }
    crate::klog!("usb hub: no free hub slot\n");
}

/// Stop servicing a hub that is being removed.  Never blocks: it flags the
/// slot and cancels the interrupt pipe.  The worker drops the hub later.  The
/// core calls this before tearing down the device.
pub fn removed(dev: Handle) {
    for slot in SLOTS.iter() {
        let state = slot.state.load(Ordering::Acquire);
        let live = state == PENDING || state == ACTIVE;
        if live && slot.dev.load(Ordering::Acquire) == dev {
            slot.state.store(REMOVING, Ordering::Release);
            let pipe = slot.pipe.swap(ptr::null_mut(), Ordering::AcqRel);
            kernel::cancel_pipe(pipe);
        }
    }
}

/// Free a slot.  Cancels the pipe if removal has not already done so.
fn retire(slot: &Slot, run: &mut Option<HubRun>) {
    let pipe = slot.pipe.swap(ptr::null_mut(), Ordering::AcqRel);
    kernel::cancel_pipe(pipe);
    drop(run.take());
    slot.nports.store(0, Ordering::Relaxed);
    slot.dev.store(ptr::null_mut(), Ordering::Release);
    slot.state.store(FREE, Ordering::Release);
}

fn service_slot(slot: &Slot, run: &mut Option<HubRun>) {
    match slot.state.load(Ordering::Acquire) {
        PENDING => {
            let dev = slot.dev.load(Ordering::Acquire);
            match Hub::start(KernelUsb::new(dev), CoreHost { dev }, KernelClock) {
                Ok(hub) => {
                    slot.nports.store(hub.nports(), Ordering::Relaxed);
                    slot.ss.store(hub.is_super_speed(), Ordering::Relaxed);
                    // Publish the pipe before ACTIVE, so a removal that lands
                    // now can still cancel it.
                    slot.pipe.store(hub.pipe_handle(), Ordering::Release);
                    *run = Some(hub);
                    hub_coldplug(run);
                    // If removal already flagged the slot, the CAS fails and
                    // the next pass retires it.
                    let _ = slot.state.compare_exchange(
                        PENDING,
                        ACTIVE,
                        Ordering::AcqRel,
                        Ordering::Acquire,
                    );
                }
                Err(e) => {
                    crate::klog!("usb hub: probe failed: {:?}\n", e);
                    slot.dev.store(ptr::null_mut(), Ordering::Release);
                    let _ = slot.state.compare_exchange(
                        PENDING,
                        FREE,
                        Ordering::AcqRel,
                        Ordering::Acquire,
                    );
                }
            }
        }
        ACTIVE => {
            if let Some(hub) = run.as_mut() {
                hub.tick();
                slot.publish(hub);
            }
        }
        REMOVING => retire(slot, run),
        _ => {}
    }
}

fn hub_coldplug(run: &mut Option<HubRun>) {
    if let Some(hub) = run.as_mut() {
        hub.coldplug();
    }
}

#[cfg_attr(test, allow(dead_code))]
extern "C" fn hub_worker() {
    loop {
        RUNS.with(|runs| {
            for (slot, run) in SLOTS.iter().zip(runs.iter_mut()) {
                service_slot(slot, run);
            }
        });
        KernelClock.sleep_ms(POLL_MS as u32);
    }
}

/// Human-readable hub state for /proc/usb.
pub fn write_diag(raw: Handle) {
    let Some(mut out) = kernel::Diag::new(raw) else {
        return;
    };
    for (i, slot) in SLOTS.iter().enumerate() {
        let state = slot.state.load(Ordering::Acquire);
        if state == FREE {
            continue;
        }
        let n = slot.nports.load(Ordering::Relaxed);
        let _ = writeln!(
            out,
            "  hub slot {}: state={} dev={:p} ports={} ss={} reports={} control_errors={} attach_refused={}",
            i,
            state_name(state),
            slot.dev.load(Ordering::Acquire),
            n,
            slot.ss.load(Ordering::Relaxed),
            slot.reports.load(Ordering::Relaxed),
            slot.control_errors.load(Ordering::Relaxed),
            slot.attach_refused.load(Ordering::Relaxed),
        );
        for (p, pd) in slot.ports.iter().enumerate().take(usize::from(n)) {
            let raw = pd.raw.load(Ordering::Relaxed);
            let _ = writeln!(
                out,
                "    port {}: {} status={:#06x} change={:#06x} resets={} reset_failures={} debounce_failures={} over_current={} attached={} attach_failures={}",
                p + 1,
                phase_name(pd.phase.load(Ordering::Relaxed)),
                raw >> 16,
                raw & 0xffff,
                pd.resets.load(Ordering::Relaxed),
                pd.reset_failures.load(Ordering::Relaxed),
                pd.debounce_failures.load(Ordering::Relaxed),
                pd.over_current.load(Ordering::Relaxed),
                pd.attached.load(Ordering::Relaxed),
                pd.attach_failures.load(Ordering::Relaxed),
            );
        }
    }
}

// --- C entry points (declared in usb_rust_glue.h) -------------------------

#[no_mangle]
pub extern "C" fn rust_usb_hub_init() {
    start_worker();
}

#[no_mangle]
pub extern "C" fn rust_usb_hub_probe(dev: *mut c_void) {
    probe(dev);
}

#[no_mangle]
pub extern "C" fn rust_usb_hub_removed(dev: *mut c_void) {
    removed(dev);
}

#[no_mangle]
pub extern "C" fn rust_usb_diag(diag: *mut c_void) {
    write_diag(diag);
    crate::usb::storage::write_diag(diag);
}
