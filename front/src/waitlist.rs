//! `DS41_WAITLIST`: requests that came while all places were taken wait here instead of being refused.
//!
//! Only the driver thread touches the list. The thread of each request waits for its answer as before and watches its client.
//! Nothing is sent to the client before the engine has taken the request, so a refusal after the wait is still a plain 503 or 529.

use crate::{env_u32, ffi, max_http_connections, think_budget::Constraint, SubmitJob, SubmitReply};
use std::cell::RefCell;
use std::collections::VecDeque;
use std::net::TcpStream;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

/// The engine never runs more requests at once, however many slots it has (`ds41::kMaxActiveRequests`).
const MAX_RUNNING: u32 = 64;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Limits {
    /// 0 = no list.
    pub requests: usize,
    pub bytes: usize,
    pub wait: Duration,
    pub running: u32,
    /// Prompt and answer together. A longer request never gets a place.
    pub tokens: usize,
}

impl Limits {
    pub fn from_env(info: &ffi::Ds41EngineInfo) -> Self {
        Self::new(info, env_u32("DS41_WAITLIST", 0), env_u32("DS41_WAITLIST_MIB", 128), env_u32("DS41_WAITLIST_SECS", 45))
    }

    pub fn new(info: &ffi::Ds41EngineInfo, requests: u32, mib: u32, secs: u32) -> Self {
        let longest = |limit: u32| if limit == 0 { usize::MAX } else { limit as usize };
        Self {
            // Each one keeps its connection. The other half is for running requests, /health and /metrics.
            requests: (requests as usize).min(max_http_connections(info.max_slots) / 2),
            bytes: (mib as usize) << 20,
            wait: Duration::from_secs(secs.into()),
            running: info.max_slots.min(MAX_RUNNING),
            tokens: longest(info.kv_pool_tokens).min(longest(info.max_model_len)),
        }
    }
}

/// How often the list looks for clients that left and requests that waited too long. In between only a free place counts.
const SWEEP: Duration = Duration::from_millis(250);

/// What the list has to know about the HTTP request behind a job.
#[derive(Default)]
pub struct Client {
    /// Its size: the thread that waits still has parts of it, for example the stop strings. And `also_holds`.
    pub bytes: usize,
    /// To see whether the client is still there. Without it the request does not wait.
    pub socket: Option<TcpStream>,
    /// The request has been in the list and has not started yet.
    waited: Arc<AtomicBool>,
    /// The engine had no place for this job, and it is tried again.
    pub refused: bool,
}

impl Client {
    pub fn new(bytes: usize, socket: &TcpStream) -> Self {
        Self { bytes, socket: socket.try_clone().ok(), ..Self::default() }
    }

    /// What a stop of the server says to a request that has not started: one that waited for a place can come again (503).
    pub fn stopped_rc(&self) -> i32 {
        if self.refused || self.waited.load(Ordering::Relaxed) { ffi::DS41_ERR_ADMISSION } else { ffi::DS41_ERR_INTERNAL }
    }

    fn has_left(&self) -> bool {
        self.socket.as_ref().is_some_and(crate::peer_closed_shared)
    }
}

thread_local! {
    /// Each HTTP thread serves one request.
    static CLIENT: RefCell<Client> = RefCell::default();
}

pub fn set_client(client: Client) {
    CLIENT.with(|c| *c.borrow_mut() = client);
}

/// For a job of this thread. A picture can make several jobs of one request, so the thread keeps its own.
pub fn client() -> Client {
    CLIENT.with(|c| {
        let c = c.borrow();
        Client { bytes: c.bytes, socket: c.socket.as_ref().and_then(|s| s.try_clone().ok()), waited: Arc::clone(&c.waited), refused: false }
    })
}

/// The request of this thread was in the list, and now the engine asked for its picture.
#[cfg(test)]
pub fn set_waited() {
    CLIENT.with(|c| c.borrow().waited.store(true, Ordering::Relaxed));
}

/// The request of this thread keeps `bytes` more, for example its input for the store.
pub fn also_holds(bytes: usize) {
    CLIENT.with(|c| c.borrow_mut().bytes += bytes);
}

/// The request of this thread keeps more in memory than the list can count.
pub fn never_wait() {
    CLIENT.with(|c| c.borrow_mut().socket = None);
}

/// What the HTTP threads see of the list.
#[derive(Default)]
pub struct Shared {
    /// There is a list at all.
    pub on: bool,
    /// The server stops: nobody waits any more.
    pub closed: AtomicBool,
    requests: AtomicU64,
    bytes: AtomicU64,
    started: AtomicU64,
    full: AtomicU64,
    expired: AtomicU64,
    left: AtomicU64,
}

impl Shared {
    pub fn prometheus(&self) -> String {
        if !self.on {
            return String::new();
        }
        let n = |v: &AtomicU64| v.load(Ordering::Relaxed);
        format!(
            "# TYPE ds41_waitlist_requests gauge\nds41_waitlist_requests {}\n\
             # TYPE ds41_waitlist_bytes gauge\nds41_waitlist_bytes {}\n\
             # TYPE ds41_waitlist_total counter\n\
             ds41_waitlist_total{{outcome=\"started\"}} {}\n\
             ds41_waitlist_total{{outcome=\"full\"}} {}\n\
             ds41_waitlist_total{{outcome=\"expired\"}} {}\n\
             ds41_waitlist_total{{outcome=\"left\"}} {}\n",
            n(&self.requests), n(&self.bytes), n(&self.started), n(&self.full), n(&self.expired), n(&self.left),
        )
    }
}

pub struct WaitList {
    limits: Limits,
    jobs: VecDeque<SubmitJob>, // by arrival
    bytes: usize,
    next_sweep: Instant,
    shared: Arc<Shared>,
}

impl WaitList {
    pub fn new(limits: Limits) -> Self {
        let shared = Arc::new(Shared { on: limits.requests > 0, ..Shared::default() });
        Self { limits, jobs: VecDeque::new(), bytes: 0, next_sweep: Instant::now(), shared }
    }

    pub fn shared(&self) -> Arc<Shared> {
        Arc::clone(&self.shared)
    }

    pub fn is_empty(&self) -> bool {
        self.jobs.is_empty()
    }

    /// Whether a running place is free. Internal requests of the engine count, so only the engine knows.
    pub fn place_free(&self, engine: &ffi::Ds41Metrics) -> bool {
        engine.active_slots < self.limits.running
    }

    /// Whether this request can start at all once a place is free. If not, the engine says at once why.
    pub fn may_hold(&self, job: &SubmitJob) -> bool {
        self.limits.requests > 0
            && !self.shared.closed.load(Ordering::Acquire)
            && job.arrived.is_some()
            && job.client.socket.is_some()
            && !job.grammar.as_ref().is_some_and(Constraint::has_schema) // nobody counts the memory of a compiled schema
            && job.prompt_ids.len().saturating_add(job.params.max_tokens.max(0) as usize) <= self.limits.tokens
    }

    /// Takes a request in, by arrival: one with a picture comes back here if the engine had to ask for its pixels.
    /// One for which there is no room is refused, also if it was here before.
    pub fn push(&mut self, job: SubmitJob) {
        let bytes = bytes(&job);
        if self.jobs.len() >= self.limits.requests || bytes > self.limits.bytes - self.bytes {
            self.shared.full.fetch_add(1, Ordering::Relaxed);
            refuse(job);
            return;
        }
        job.client.waited.store(true, Ordering::Relaxed);
        self.bytes += bytes;
        let at = self.jobs.partition_point(|j| j.arrived <= job.arrived);
        self.jobs.insert(at, job);
        self.publish();
    }

    pub fn pop(&mut self) -> Option<SubmitJob> {
        let job = self.jobs.pop_front()?;
        self.bytes -= bytes(&job);
        self.publish();
        Some(job)
    }

    /// Every request passes here right before the engine gets it. One that waited may be too late, also if it left the list in
    /// time and then had to read its picture again. Such a one is answered.
    pub fn may_start(&self, job: SubmitJob) -> Option<SubmitJob> {
        if !job.client.waited.load(Ordering::Relaxed) {
            return Some(job);
        }
        let left = job.cancelled.load(Ordering::SeqCst) || job.client.has_left();
        self.keep(job, left, Instant::now())
    }

    /// The engine has taken the request.
    pub fn started(&self, job: &SubmitJob) {
        if job.client.waited.swap(false, Ordering::Relaxed) {
            self.shared.started.fetch_add(1, Ordering::Relaxed);
        }
    }

    /// Four times a second: drops those whose client has left and refuses those that waited too long, or all if the server stops.
    pub fn sweep(&mut self) {
        let now = Instant::now();
        if self.jobs.is_empty() || now < self.next_sweep {
            return;
        }
        self.next_sweep = now + SWEEP;
        for job in std::mem::take(&mut self.jobs) {
            let left = job.cancelled.load(Ordering::SeqCst); // its own thread looks at the connection
            self.bytes -= bytes(&job);
            if let Some(job) = self.keep(job, left, now) {
                self.bytes += bytes(&job);
                self.jobs.push_back(job);
            }
        }
        self.publish();
    }

    /// Gives the job back if it may still start. Otherwise it is counted and answered.
    fn keep(&self, job: SubmitJob, left: bool, now: Instant) -> Option<SubmitJob> {
        let closed = self.shared.closed.load(Ordering::Acquire);
        if left {
            self.shared.left.fetch_add(1, Ordering::Relaxed);
            fail(job, ffi::DS41_ERR_CANCELLED);
        } else if closed {
            refuse(job);
        } else if job.arrived.is_some_and(|t| now.saturating_duration_since(t) >= self.limits.wait) {
            self.shared.expired.fetch_add(1, Ordering::Relaxed);
            refuse(job);
        } else {
            return Some(job);
        }
        None
    }

    /// Answers everybody with an error of the engine.
    pub fn fail_all(&mut self, rc: i32) {
        self.bytes = 0;
        self.jobs.drain(..).for_each(|job| fail(job, rc));
        self.publish();
    }

    fn publish(&self) {
        self.shared.requests.store(self.jobs.len() as u64, Ordering::Relaxed);
        self.shared.bytes.store(self.bytes as u64, Ordering::Relaxed);
    }
}

impl Drop for WaitList {
    fn drop(&mut self) {
        self.jobs.clear(); // the other ends of their channels see that no answer comes
        self.bytes = 0;
        self.publish();
    }
}

fn fail(mut job: SubmitJob, rc: i32) {
    let reply = SubmitReply::failed(rc, &mut job);
    let _ = job.reply_rc.send(reply);
}

/// The same answer as without a list: all places are taken.
fn refuse(job: SubmitJob) {
    fail(job, ffi::DS41_ERR_ADMISSION);
}

fn bytes(job: &SubmitJob) -> usize {
    job.client.bytes + std::mem::size_of_val(job.prompt_ids.as_slice()) + job.images.iter().map(|i| i.held_bytes()).sum::<usize>()
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::mpsc::{sync_channel, Receiver};

    fn job(tokens: usize, arrived: Instant) -> (SubmitJob, Receiver<SubmitReply>) {
        let (reply_rc, reply) = sync_channel(1);
        let params = ffi::Ds41ReqParams {
            request_id: 1, seed: 1, temperature: 0.0, top_p: 1.0, top_k: 0, max_tokens: 1, reasoning_effort: 0, thinking_mode: 0,
        };
        let job = SubmitJob {
            params, prompt_ids: vec![0; tokens], images: Vec::new(), opts: Default::default(), grammar: None,
            cancelled: Arc::default(), reply_rc, tok_tx: crate::StepSender::new(Arc::default(), 1).0, reserve: Arc::default(), queued_at: None,
            arrived: Some(arrived), client: Client::default(),
        };
        (job, reply)
    }

    fn list(requests: usize, bytes: usize, wait: Duration) -> WaitList {
        WaitList::new(Limits { requests, bytes, wait, running: 1, tokens: 1000 })
    }

    const MINUTE: Duration = Duration::from_secs(60);

    #[test]
    fn who_gave_up_does_not_come_back_to_the_inbox() {
        let mut inbox = crate::DriverInbox::default();
        let (count, now) = (AtomicU64::new(3), Instant::now());
        let (mut taken, replies): (VecDeque<_>, Vec<_>) = [10, 20, 30].map(|n| job(n, now)).into_iter().unzip();
        inbox.submits.push_back(job(40, now).0);
        taken[1].cancelled.store(true, Ordering::Release);
        inbox.return_submits(&mut taken, &count);
        assert_eq!(inbox.submits.iter().map(|j| j.prompt_ids.len()).collect::<Vec<_>>(), [10, 30, 40]);
        assert_eq!((taken.len(), count.into_inner()), (0, 3));
        let answers = replies.iter().map(|r| r.try_recv().ok().map(|a| a.rc)).collect::<Vec<_>>();
        assert_eq!(answers, [None, Some(ffi::DS41_ERR_CANCELLED), None]);
    }

    #[test]
    fn a_returning_request_keeps_its_turn_but_never_pushes_others_out() {
        let mut list = list(3, 400, MINUTE);
        let t = Instant::now();
        let after = |ms| t + Duration::from_millis(ms);
        let (a, _a) = job(40, after(2));
        let (b, b_reply) = job(10, after(3));
        list.push(a);
        list.push(b);
        // It was here first, and now its pixels are too much for what is left, or for the whole list.
        for tokens in [51, 101] {
            let (back, reply) = job(tokens, after(1));
            list.push(back);
            assert_eq!(reply.try_recv().unwrap().rc, ffi::DS41_ERR_ADMISSION);
        }
        let (back, _back) = job(50, after(1));
        list.push(back);
        assert_eq!((list.jobs.len(), list.bytes), (3, 400));
        let (more, more_reply) = job(0, after(4));
        list.push(more);
        assert_eq!(more_reply.try_recv().unwrap().rc, ffi::DS41_ERR_ADMISSION);
        assert!(b_reply.try_recv().is_err());
        for ms in 1..=3 {
            assert_eq!(list.pop().unwrap().arrived, Some(after(ms)));
        }
        assert!(list.is_empty() && list.bytes == 0);
    }

    #[test]
    fn the_whole_request_counts() {
        let mut list = list(3, 1000, MINUTE);
        let (mut long_stop, reply) = job(1, Instant::now());
        long_stop.client.bytes = 997;
        list.push(long_stop);
        assert_eq!(reply.try_recv().unwrap().rc, ffi::DS41_ERR_ADMISSION);
    }

    #[test]
    fn nobody_starts_after_hanging_up_or_after_the_time_or_the_stop() {
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let connect = || {
            let client = TcpStream::connect(listener.local_addr().unwrap()).unwrap();
            (client, listener.accept().unwrap().0)
        };
        let mut list = list(9, 1000, MINUTE);
        let now = Instant::now();
        let ((leaves, left), (stays, stayed)) = (connect(), connect());
        let (mut a, a_reply) = job(1, now);
        let (mut b, b_reply) = job(1, now);
        a.client.socket = Some(left);
        b.client.socket = Some(stayed);
        list.push(a);
        list.push(b);
        // Nobody has looked at the connection since the client closed it.
        drop(leaves);
        while !list.jobs[0].client.has_left() {
            std::thread::sleep(Duration::from_millis(1));
        }
        let mut next = || {
            let job = list.pop()?;
            list.may_start(job)
        };
        assert!(next().is_none());
        let next = next().unwrap();
        assert!(next.client.socket.is_some() && list.is_empty());
        assert_eq!(a_reply.try_recv().unwrap().rc, ffi::DS41_ERR_CANCELLED);
        // It left the list in time, reads its picture again and is too late then.
        let late = SubmitJob { arrived: now.checked_sub(MINUTE), ..next };
        assert!(list.may_start(late).is_none());
        assert_eq!(b_reply.try_recv().unwrap().rc, ffi::DS41_ERR_ADMISSION);
        // Only what the engine takes counts as started.
        let (taken, _taken) = job(1, now);
        list.push(taken);
        let taken = list.pop().and_then(|j| list.may_start(j)).unwrap();
        assert_eq!(list.shared.started.load(Ordering::Relaxed), 0);
        list.started(&taken);
        list.started(&taken);
        let (c, c_reply) = job(1, now);
        list.push(c);
        list.shared.closed.store(true, Ordering::Release);
        assert!(list.pop().and_then(|j| list.may_start(j)).is_none());
        // One that never waited has no time limit of the list.
        assert!(list.may_start(job(1, now).0).is_some());
        assert_eq!(c_reply.try_recv().unwrap().rc, ffi::DS41_ERR_ADMISSION);
        let count = |v: &AtomicU64| v.load(Ordering::Relaxed);
        assert_eq!([&list.shared.started, &list.shared.left, &list.shared.expired].map(count), [1, 1, 1]);
        drop(stays);
    }

    #[test]
    fn the_list_leaves_half_of_the_connections() {
        let info = |max_slots| ffi::Ds41EngineInfo { max_slots, ..unsafe { std::mem::zeroed() } };
        assert_eq!(Limits::new(&info(16), 5000, 1, 1).requests, 128);
        assert_eq!(Limits::new(&info(64), 100, 1, 1).requests, 100);
        assert_eq!((Limits::new(&info(16), 1, 1, 1).running, Limits::new(&info(128), 1, 1, 1).running), (16, 64));
    }
}
