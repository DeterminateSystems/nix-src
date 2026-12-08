#include "nix/util/signals.hh"
#include "nix/util/util.hh"
#include "nix/util/error.hh"
#include "nix/util/system-error.hh"
#include "nix/util/fun.hh"
#include "nix/util/sync.hh"
#include "nix/util/terminal.hh"

#include "unix/signals-private.hh"

#include <mutex>
#include <thread>

namespace nix {

void Interrupted::anchor() {}

void Cancelled::anchor() {}

std::atomic<bool> unix::_isInterrupted = false;

[[gnu::tls_model("initial-exec")]] thread_local std::function<bool()> unix::interruptCheck;

void unix::_interrupted()
{
    /* Block user interrupts while an exception is being handled.
       Throwing an exception while another exception is being handled
       kills the program! */
    if (!std::uncaught_exceptions()) {
        throw Interrupted("interrupted by the user");
    }
}

//////////////////////////////////////////////////////////////////////

/* We keep track of signal callbacks using integer tokens, so we can iterate
   safely without having to lock the data structure while executing arbitrary
   functions.
 */
struct SignalCallbacks
{
    typedef int64_t Token;

    /* We use unique tokens so that we can't accidentally delete the wrong
       handler because of an erroneous double delete. */
    Token nextToken = 0;

    /* Each per-signal map is used as a list, see SignalCallbacks comment. */
    std::map<SignalType, std::map<Token, fun<void()>>> callbacks;
};

InterruptCallback::~InterruptCallback() {}

/* Required to avoid static initialization order fiasco. This allows global
   objects to safely register callbacks. */
static Sync<SignalCallbacks> & getSignalCallbacks()
{
    /* Intentionally leak, according to the Construct On First Use Idiom.
       An alternative is to use the Nifty Counter Idiom, but
       SignalCallbacks' destructor is not very important. */
    static Sync<SignalCallbacks> * _signalCallbacks = new Sync<SignalCallbacks>();
    return *_signalCallbacks;
}

/* Held while looking up and running a callback, and while deregistering
   one, so that deregistration waits for running callbacks. This is
   necessary because callbacks typically refer to objects that are
   destroyed right after deregistration. */
static std::mutex & getCallbackMutex()
{
    static std::mutex * callbackMutex = new std::mutex();
    return *callbackMutex;
}

static void triggerSignalCallbacks(SignalType type)
{
    SignalCallbacks::Token i = 0;
    while (true) {
        std::lock_guard callbackLock(getCallbackMutex());
        std::function<void()> callback;
        {
            auto signalCallbacks(getSignalCallbacks().lock());
            auto it = signalCallbacks->callbacks.find(type);
            if (it == signalCallbacks->callbacks.end())
                break;
            auto lb = it->second.lower_bound(i);
            if (lb == it->second.end())
                break;

            callback = lb->second;
            i = lb->first + 1;
        }

        try {
            callback();
        } catch (...) {
            ignoreExceptionInDestructor();
        }
    }
}

static void signalHandlerThread(sigset_t set)
{
    using namespace nix::unix;
    while (true) {
        int signal = 0;
        sigwait(&set, &signal);

        if (signal == SIGINT || signal == SIGTERM || signal == SIGHUP)
            triggerInterrupt();

        else if (signal == SIGWINCH) {
            updateWindowSize();
            triggerSignalCallbacks(SignalType::Winch);
        }

        else if (signal == SIGCONT) {
            /* The terminal may have been resized while we were
               stopped, and we won't have received SIGWINCH for it,
               since the kernel only sends it to the foreground process
               group. */
            updateWindowSize();
            triggerSignalCallbacks(SignalType::Cont);
        }

#ifndef __FreeBSD__
        else if (signal == SIGTSTP) {
            triggerSignalCallbacks(SignalType::Stop);
            /* Since we consumed SIGTSTP via sigwait(), its default
               action (stopping the process) no longer happens, so stop
               ourselves explicitly. SIGSTOP cannot be blocked. On
               resumption, SIGCONT is delivered via sigwait() as
               usual.

               FIXME: This races with the shell. The rest of the process
               group stops right away, so the shell may already have
               continued the job (e.g. a scripted `fg`) before we get
               here. That SIGCONT doesn't cancel this SIGSTOP, so we stay
               stopped. */
            kill(getpid(), SIGSTOP);
        }
#endif
    }
}

void unix::triggerInterrupt()
{
    _isInterrupted = true;

    triggerSignalCallbacks(SignalType::Int);
}

void unix::suspend()
{
    Sync<bool> resumed{false};
    std::condition_variable resumedCV;

    auto contCallback = createSignalCallback(SignalType::Cont, [&]() {
        *resumed.lock() = true;
        resumedCV.notify_all();
    });

    /* Like the terminal, stop the entire process group, so that a
       parent in the same group (such as a non-interactive shell running
       us) is stopped as well. Otherwise the shell that started the job
       wouldn't regain control.

       Use SIGSTOP rather than SIGTSTP. The signal handler thread
       consumes SIGTSTP and only then stops this process, so the other
       processes in the group could be stopped and continued by the
       shell before that happens, leaving us stopped. With SIGSTOP, the
       kernel stops us, and a SIGCONT that arrives before we've stopped
       cancels the stop. */
    if (kill(0, SIGSTOP))
        throw SysError("stopping the process group");

    /* kill() may return before this process has stopped (e.g. if the
       kernel delivered the signal to another thread), so wait for the
       SIGCONT that resumes us. */
    auto state(resumed.lock());
    state.wait(resumedCV, [&]() { return *state; });
}

sigset_t unix::savedSignalMask;
bool unix::savedSignalMaskIsSet = false;

std::optional<struct sigaction> unix::savedSigxfszAction;

void unix::saveSignalMask()
{
    if (sigprocmask(SIG_BLOCK, nullptr, &savedSignalMask))
        throw SysError("querying signal mask");

    savedSignalMaskIsSet = true;
}

void unix::startSignalHandlerThread()
{
    updateWindowSize();

    saveSignalMask();

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGHUP);
    sigaddset(&set, SIGPIPE);
    sigaddset(&set, SIGWINCH);
    sigaddset(&set, SIGCONT);
#ifndef __FreeBSD__
    /* Not on FreeBSD, where SIGTSTP doubles as NIX_SIG_MULTI_INT and is
       delivered to specific threads using pthread_kill(). */
    sigaddset(&set, SIGTSTP);
#endif
    if (pthread_sigmask(SIG_BLOCK, &set, nullptr))
        throw SysError("blocking signals");

    /* Ignore SIGXFSZ, so that a write that exceeds the file size limit
       (RLIMIT_FSIZE) fails with EFBIG rather than killing the
       process. */
    struct sigaction act, oldAct;
    sigemptyset(&act.sa_mask);
    act.sa_flags = 0;
    act.sa_handler = SIG_IGN;
    if (sigaction(SIGXFSZ, &act, &oldAct))
        throw SysError("ignoring SIGXFSZ");
    savedSigxfszAction = oldAct;

    std::thread(signalHandlerThread, set).detach();
}

void unix::restoreSignals()
{
    // If startSignalHandlerThread wasn't called, that means we're not running
    // in a proper libmain process, but a process that presumably manages its
    // own signal handlers. Such a process should call either
    //  - initNix(), to be a proper libmain process
    //  - startSignalHandlerThread(), to resemble libmain regarding signal
    //    handling only
    //  - saveSignalMask(), for processes that define their own signal handling
    //    thread
    // TODO: Warn about this? Have a default signal mask? The latter depends on
    //       whether we should generally inherit signal masks from the caller.
    //       I don't know what the larger unix ecosystem expects from us here.
    if (!savedSignalMaskIsSet)
        return;

    if (sigprocmask(SIG_SETMASK, &savedSignalMask, nullptr))
        throw SysError("restoring signals");

    /* Ignored signals stay ignored across execve(). */
    if (savedSigxfszAction && sigaction(SIGXFSZ, &*savedSigxfszAction, nullptr))
        throw SysError("restoring SIGXFSZ");
}

namespace {

/* RAII helper to automatically deregister a callback. */
struct InterruptCallbackImpl : InterruptCallback
{
    SignalType type;
    SignalCallbacks::Token token;

    InterruptCallbackImpl(SignalType type, SignalCallbacks::Token token)
        : type(type)
        , token(token)
    {
    }

    InterruptCallbackImpl(InterruptCallbackImpl &&) = delete;
    InterruptCallbackImpl(const InterruptCallbackImpl &) = delete;
    InterruptCallbackImpl & operator=(InterruptCallbackImpl &&) = delete;
    InterruptCallbackImpl & operator=(const InterruptCallbackImpl &) = delete;

    ~InterruptCallbackImpl() override
    {
        std::lock_guard callbackLock(getCallbackMutex());
        auto signalCallbacks(getSignalCallbacks().lock());
        signalCallbacks->callbacks[type].erase(token);
    }
};

} // namespace

std::unique_ptr<InterruptCallback> createSignalCallback(SignalType type, fun<void()> callback)
{
    auto signalCallbacks(getSignalCallbacks().lock());
    auto token = signalCallbacks->nextToken++;
    signalCallbacks->callbacks[type].emplace(token, callback);
    return std::make_unique<InterruptCallbackImpl>(type, token);
}

std::unique_ptr<InterruptCallback> createInterruptCallback(fun<void()> callback)
{
    return createSignalCallback(SignalType::Int, std::move(callback));
}

} // namespace nix
