//! Worker threads for the line rendering: chunks go out in stream order, come back in any order
//! and are handed on in order again. With one thread (or none) chunks are rendered inline.

use crate::render::{render_chunk, Chunk, Kernels, Scratch};
use std::collections::BTreeMap;
use std::sync::mpsc::{channel, Receiver, Sender};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;

/// Worker threads to use for `threads == 0` (auto): the cores but one (the caller's thread runs
/// the serial stage), at most 8. `MARVINDECODE_THREADS` overrides it.
pub fn auto_threads() -> usize {
    if let Some(n) = std::env::var("MARVINDECODE_THREADS")
        .ok()
        .and_then(|v| v.parse::<usize>().ok())
    {
        return n.clamp(1, 64);
    }
    let cores = std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(1);
    cores.saturating_sub(1).clamp(1, 8)
}

pub struct Pipeline {
    kern: Arc<Kernels>,
    // threaded
    jobs: Option<Sender<Chunk>>,
    done: Option<Receiver<Chunk>>,
    workers: Vec<JoinHandle<()>>,
    in_flight: usize,
    max_in_flight: usize,
    // inline
    scratch: Scratch,
    // ordering
    next_seq: u64,
    next_out: u64,
    ready: BTreeMap<u64, Chunk>,
    spare: Vec<Chunk>,
}

impl Pipeline {
    /// `threads`: rendering threads (0 = auto, 1 = inline on the caller's thread).
    pub fn new(threads: usize, ntsc: bool) -> Self {
        let n = if threads == 0 {
            auto_threads()
        } else {
            threads
        };
        let kern = Arc::new(Kernels::new(ntsc));
        let mut p = Pipeline {
            kern: kern.clone(),
            jobs: None,
            done: None,
            workers: Vec::new(),
            in_flight: 0,
            max_in_flight: 0,
            scratch: Scratch::new(),
            next_seq: 0,
            next_out: 0,
            ready: BTreeMap::new(),
            spare: Vec::new(),
        };
        if n > 1 {
            let (jtx, jrx) = channel::<Chunk>();
            let (dtx, drx) = channel::<Chunk>();
            let jrx = Arc::new(Mutex::new(jrx));
            for i in 0..n {
                let jrx = jrx.clone();
                let dtx = dtx.clone();
                let kern = kern.clone();
                let h = std::thread::Builder::new()
                    .name(format!("marvindecode-{i}"))
                    .spawn(move || {
                        let mut s = Scratch::new();
                        loop {
                            let next = jrx.lock().map(|r| r.recv());
                            let mut c = match next {
                                Ok(Ok(c)) => c,
                                _ => break,
                            };
                            // a panic (a bug) must not lose the chunk: the decoder waits for it
                            let ok = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                                render_chunk(&kern, &mut c, &mut s)
                            }))
                            .is_ok();
                            if !ok {
                                c.out.resize(c.jobs.len() * crate::render::WIDTH * 2, 0);
                                c.plain_out
                                    .resize(c.plain.len() * crate::render::FULL_WIDTH * 2, 0);
                                s = Scratch::new();
                            }
                            if dtx.send(c).is_err() {
                                break;
                            }
                        }
                    });
                match h {
                    Ok(h) => p.workers.push(h),
                    Err(_) => break,
                }
            }
            if !p.workers.is_empty() {
                p.jobs = Some(jtx);
                p.done = Some(drx);
                // a few chunks per thread keep them busy; more only adds latency
                p.max_in_flight = 3 * p.workers.len() + 2;
            }
        }
        p.kern.hist.set_in_flight(p.max_in_flight.max(1));
        p
    }

    pub fn threads(&self) -> usize {
        self.workers.len().max(1)
    }

    pub fn kernels(&self) -> &Kernels {
        &self.kern
    }

    /// An empty chunk to fill (its buffers reused).
    pub fn chunk(&mut self) -> Chunk {
        let mut c = self.spare.pop().unwrap_or_default();
        c.clear();
        c
    }

    /// A chunk that was handed on and is done with.
    pub fn recycle(&mut self, c: Chunk) {
        if self.spare.len() < 8 {
            self.spare.push(c);
        }
    }

    pub fn submit(&mut self, mut c: Chunk) {
        c.seq = self.next_seq;
        self.next_seq += 1;
        if self.jobs.is_some() {
            while self.in_flight >= self.max_in_flight {
                self.wait_one();
            }
            match self.jobs.as_ref().unwrap().send(c) {
                Ok(()) => self.in_flight += 1,
                Err(e) => {
                    // the workers are gone (cannot happen short of a panic): render here
                    let mut c = e.0;
                    render_chunk(&self.kern, &mut c, &mut self.scratch);
                    self.ready.insert(c.seq, c);
                }
            }
        } else {
            render_chunk(&self.kern, &mut c, &mut self.scratch);
            self.ready.insert(c.seq, c);
        }
    }

    fn wait_one(&mut self) {
        match self.done.as_ref().map(|d| d.recv()) {
            Some(Ok(c)) => {
                self.in_flight -= 1;
                self.ready.insert(c.seq, c);
            }
            _ => self.in_flight = 0,
        }
    }

    /// The next chunk in stream order that is rendered; with `wait`, waits for it if it was submitted.
    pub fn next(&mut self, wait: bool) -> Option<Chunk> {
        loop {
            if let Some(d) = &self.done {
                while let Ok(c) = d.try_recv() {
                    self.in_flight -= 1;
                    self.ready.insert(c.seq, c);
                }
            }
            if let Some(c) = self.ready.remove(&self.next_out) {
                self.next_out += 1;
                return Some(c);
            }
            if !wait || self.next_out >= self.next_seq || self.in_flight == 0 {
                return None;
            }
            self.wait_one();
        }
    }
}

impl Drop for Pipeline {
    fn drop(&mut self) {
        self.jobs = None; // the workers' recv fails: they end
        for h in self.workers.drain(..) {
            let _ = h.join();
        }
    }
}
