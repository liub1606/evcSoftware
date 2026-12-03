// dutyControl - runs the two krakens on the gearbox
//
// Motor 1 is the leader and gets the throttle. Motor 2 follows it and spins
// the same way. Throttle goes from 0 to 1, forward only.
//
// Build:
//   cd ~/build && cmake --build .
//
// Run:
//   sudo ./dutyControl              serial from /dev/ttyACM0
//   sudo ./dutyControl -k           keyboard (up/down = +/-0.05, q = quit)
//   sudo ./dutyControl --leader-id 1 --follower-id 2    (those are the defaults)
//
// Serial is 115200 8N1, one number per line like "0.35". If nothing valid
// comes in for 100ms the motors stop, so keep sending. Junk lines also stop it.
//
// Ctrl-C to quit. The motors cut out on their own ~200ms after the program dies.
//
// The terminal shows throttle + volts/amps/temp/rpm for both motors. If the
// gearbox is happy the two rpm numbers should match (same sign).
// Same data gets logged to evc_telemetry.csv (t_ms is time since boot).
//
// If either motor drops off CAN, both go to neutral.
// If the motors fight each other (buzzing, lots of amps, barely turning),
// change Aligned to Opposed where follow is set up in main().

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <fcntl.h>
#include <termios.h>
#include <unistd.h>

#include "ctre/phoenix6/TalonFX.hpp"
#include "ctre/phoenix6/controls/DutyCycleOut.hpp"
#include "ctre/phoenix6/controls/Follower.hpp"
#include "ctre/phoenix6/controls/NeutralOut.hpp"
#include "ctre/phoenix6/unmanaged/Unmanaged.hpp"

using namespace std::chrono_literals;
using ctre::phoenix6::hardware::TalonFX;
using Clock = std::chrono::steady_clock;

const char* SERIAL_PORT = "/dev/ttyACM0";
const char* CAN_BUS = "can0";
const auto SERIAL_TIMEOUT = 100ms;
const double KEY_STEP = 0.05;

bool keyboardMode = false;
int leaderId = 1;
int followerId = 2;

std::unique_ptr<TalonFX> leader;
std::unique_ptr<TalonFX> follower;

std::atomic<bool> running{true};
std::atomic<double> serialThrottle{0.0};
std::atomic<long long> lastSerialRx{0};  // 0 = haven't heard anything (yet)
std::atomic<double> shownThrottle{0.0};
std::atomic<bool> canOkay{true};

std::mutex printLock;
bool showPanel = false;
int panelLines = 0;

termios oldStdin;
bool stdinIsRaw = false;

long long nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now().time_since_epoch()).count();
}

bool serialFresh() {
    long long last = lastSerialRx.load();
    return last != 0 && std::chrono::nanoseconds(nowNs() - last) <= SERIAL_TIMEOUT;
}

bool parseArgs(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "-k" || a == "--keyboard") {
            keyboardMode = true;
        } else if ((a == "--leader-id" || a == "--follower-id") && i + 1 < argc) {
            int id = atoi(argv[++i]);
            if (id < 0 || id > 62) {
                fprintf(stderr, "CAN id has to be 0-62\n");
                return false;
            }
            if (a == "--leader-id") leaderId = id;
            else followerId = id;
        } else if (a == "-h" || a == "--help") {
            printf("usage: %s [-k|--keyboard] [--leader-id N] [--follower-id N]\n", argv[0]);
            printf("reads serial from %s unless -k. ids default to 1 and 2.\n", SERIAL_PORT);
            exit(0);
        } else {
            fprintf(stderr, "don't know what '%s' is, try --help\n", a.c_str());
            return false;
        }
    }
    if (leaderId == followerId) {
        fprintf(stderr, "leader and follower can't have the same id\n");
        return false;
    }
    return true;
}

void restoreStdin() {
    if (stdinIsRaw) {
        tcsetattr(STDIN_FILENO, TCSANOW, &oldStdin);
        stdinIsRaw = false;
    }
}

void rawStdin() {
    tcgetattr(STDIN_FILENO, &oldStdin);
    termios t = oldStdin;
    t.c_lflag &= ~(ICANON | ECHO);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &t);
    stdinIsRaw = true;
    atexit(restoreStdin);
}

// prints a message without messing up the live panel
void say(const char* fmt, ...) {
    std::lock_guard<std::mutex> lock(printLock);
    if (panelLines > 0) printf("\033[%dA\r\033[J", panelLines);
    panelLines = 0;
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    fflush(stdout);
}

int openSerial() {
    int fd = open(SERIAL_PORT, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "couldn't open %s (is it plugged in?)\n", SERIAL_PORT);
        return -1;
    }
    termios tty{};
    tcgetattr(fd, &tty);
    cfsetispeed(&tty, B115200);
    cfsetospeed(&tty, B115200);
    tty.c_cflag &= ~(CSIZE | PARENB | CSTOPB | CRTSCTS);
    tty.c_cflag |= CS8 | CLOCAL | CREAD;
    tty.c_lflag = 0;
    tty.c_oflag = 0;
    tty.c_iflag = 0;
    // don't block forever on read, otherwise ctrl-c hangs when nothing's sending
    tty.c_cc[VMIN] = 0;
    tty.c_cc[VTIME] = 1;
    if (tcsetattr(fd, TCSANOW, &tty) != 0) {
        fprintf(stderr, "couldn't set up %s\n", SERIAL_PORT);
        close(fd);
        return -1;
    }
    return fd;
}

void readSerial(int fd) {
    char buf[256];
    std::string line;
    while (running) {
        int n = read(fd, buf, sizeof(buf));
        for (int i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\r') continue;
            if (c != '\n') {
                line += c;
                continue;
            }
            double duty;
            auto [end, err] = std::from_chars(line.data(), line.data() + line.size(), duty);
            if (err == std::errc() && end == line.data() + line.size()) {
                serialThrottle = std::clamp(duty, 0.0, 1.0);
                lastSerialRx = nowNs();
            } else {
                // garbage -> stop
                serialThrottle = 0.0;
                lastSerialRx = 0;
            }
            line.clear();
        }
    }
}

double readKeys(double throttle) {
    // arrow keys come in as ESC [ A / ESC [ B
    static int esc = 0;
    char buf[32];
    int n = read(STDIN_FILENO, buf, sizeof(buf));
    if (n == 0) esc = 0;
    for (int i = 0; i < n; i++) {
        char c = buf[i];
        if (esc == 0) {
            if (c == 27) esc = 1;
            else if (c == 'q' || c == 'Q') running = false;
        } else if (esc == 1) {
            esc = (c == '[' || c == 'O') ? 2 : 0;
        } else {
            if (c == 'A') throttle = std::min(1.0, throttle + KEY_STEP);
            if (c == 'B') throttle = std::max(0.0, throttle - KEY_STEP);
            esc = 0;
            if (!showPanel) printf("throttle %.2f\n", throttle);
        }
    }
    return throttle;
}

void setupMotors() {
    leader = std::make_unique<TalonFX>(leaderId, CAN_BUS);
    follower = std::make_unique<TalonFX>(followerId, CAN_BUS);

    for (TalonFX* m : {leader.get(), follower.get()}) {
        m->GetSupplyVoltage().SetUpdateFrequency(20_Hz);
        m->GetStatorCurrent().SetUpdateFrequency(50_Hz);
        m->GetDeviceTemp().SetUpdateFrequency(10_Hz);
        m->GetVelocity().SetUpdateFrequency(20_Hz);
    }
    // follower copies this, faster = tighter sync
    leader->GetDutyCycle().SetUpdateFrequency(100_Hz);

    printf("leader is id %d, follower is id %d (same direction)\n", leaderId, followerId);
}

// phoenix disables the motors if this stops getting called
void keepEnabled() {
    while (running) {
        ctre::phoenix::unmanaged::FeedEnable(200);
        std::this_thread::sleep_for(50ms);
    }
}

struct Reading {
    double volts, amps, temp, rpm;
    bool ok;
};

Reading readMotor(TalonFX& m) {
    auto& volts = m.GetSupplyVoltage();
    auto& amps = m.GetStatorCurrent();
    auto& temp = m.GetDeviceTemp();
    auto& vel = m.GetVelocity();
    volts.Refresh();
    amps.Refresh();
    temp.Refresh();
    vel.Refresh();
    return {volts.GetValue().value(), amps.GetValue().value(), temp.GetValue().value(),
            vel.GetValue().value() * 60.0, volts.GetStatus().IsOK()};
}

void printRow(const char* name, int id, const Reading& r) {
    if (r.ok)
        printf("\r\033[K%s id %-2d %9.2f %8.1f %8.1f %+8.0f\n", name, id, r.volts, r.amps, r.temp, r.rpm);
    else
        printf("\r\033[K%s id %-2d    -- not responding --\n", name, id);
}

void drawPanel(const Reading& m1, const Reading& m2) {
    std::lock_guard<std::mutex> lock(printLock);
    // jump back up and draw over the old one
    if (panelLines > 0) printf("\033[%dA", panelLines);

    const char* input = "keyboard";
    if (!keyboardMode) input = serialFresh() ? "serial ok" : "serial NO SIGNAL";

    printf("\r\033[Kthrottle %.2f   input: %-16s  CAN: %s\n",
           shownThrottle.load(), input, canOkay ? "ok" : "LOST");
    printf("\r\033[K                   volts     amps     temp      rpm\n");
    printRow("motor 1", leaderId, m1);
    printRow("motor 2", followerId, m2);
    printf("\r\033[K%s\n", keyboardMode ? "[up/down throttle, q quit]" : "[ctrl-c to quit]");
    panelLines = 5;
    fflush(stdout);
}

void telemetry() {
    std::ofstream csv("evc_telemetry.csv");
    csv << "t_ms,vbus_1,stator_a_1,temp_c_1,rpm_1,vbus_2,stator_a_2,temp_c_2,rpm_2\n";
    char line[256];
    while (running) {
        std::this_thread::sleep_for(100ms);
        Reading m1 = readMotor(*leader);
        Reading m2 = readMotor(*follower);
        snprintf(line, sizeof(line), "%lld,%.3f,%.2f,%.1f,%.0f,%.3f,%.2f,%.1f,%.0f\n",
                 nowNs() / 1000000, m1.volts, m1.amps, m1.temp, m1.rpm,
                 m2.volts, m2.amps, m2.temp, m2.rpm);
        csv << line;
        if (showPanel) drawPanel(m1, m2);
    }
}

int main(int argc, char** argv) {
    if (!parseArgs(argc, argv)) return 1;
    showPanel = isatty(STDOUT_FILENO);  // no panel if output is going to a file
    signal(SIGINT, [](int) { running = false; });

    int serialFd = -1;
    std::thread serialThread;
    if (keyboardMode) {
        rawStdin();
    } else {
        serialFd = openSerial();
        if (serialFd < 0) return 1;
        serialThread = std::thread(readSerial, serialFd);
    }

    setupMotors();
    std::thread enableThread(keepEnabled);
    std::thread telemetryThread(telemetry);

    ctre::phoenix6::controls::DutyCycleOut drive{0.0};
    ctre::phoenix6::controls::Follower follow{leaderId, ctre::phoenix6::signals::MotorAlignmentValue::Aligned};
    ctre::phoenix6::controls::NeutralOut neutral{};

    double throttle = 0.0;
    bool wasLost = false;
    auto nextTick = Clock::now();

    // main loop, 100Hz
    while (running) {
        nextTick += 10ms;

        if (keyboardMode) throttle = readKeys(throttle);
        else throttle = serialFresh() ? serialThrottle.load() : 0.0;

        leader->GetSupplyVoltage().Refresh();
        follower->GetSupplyVoltage().Refresh();
        bool leaderOk = leader->GetSupplyVoltage().GetStatus().IsOK();
        bool followerOk = follower->GetSupplyVoltage().GetStatus().IsOK();

        if (leaderOk && followerOk) {
            if (wasLost) say("CAN is back\n");
            drive.Output = throttle;
            leader->SetControl(drive);
            follower->SetControl(follow);
        } else {
            if (!wasLost)
                say("lost CAN (leader %s, follower %s), stopping both\n",
                    leaderOk ? "ok" : "gone", followerOk ? "ok" : "gone");
            // don't let one motor drive the gearbox by itself
            throttle = 0.0;
            if (leaderOk) leader->SetControl(neutral);
            if (followerOk) follower->SetControl(neutral);
        }
        wasLost = !(leaderOk && followerOk);
        canOkay = !wasLost;
        shownThrottle = throttle;

        auto now = Clock::now();
        if (nextTick > now) std::this_thread::sleep_until(nextTick);
        else nextTick = now;
    }

    if (serialThread.joinable()) serialThread.join();
    enableThread.join();
    telemetryThread.join();
    if (serialFd >= 0) close(serialFd);
    restoreStdin();
    printf("bye\n");
    return 0;
}
