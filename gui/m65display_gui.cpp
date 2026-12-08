// m65display-gui — browse a MEGA65's memory, send programs, run them and read
// their results over Ethernet, with the m65display library (wxWidgets).
//
// All MEGA65 traffic runs on one worker thread (a Mega65 object is not
// thread-safe); results come back to the window with CallAfter.

#include <wx/filedlg.h>
#include <wx/grid.h>
#include <wx/notebook.h>
#include <wx/spinctrl.h>
#include <wx/wx.h>

#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "m65display/m65display.hpp"

using namespace m65display;

namespace {

/** Runs jobs one after another on its own thread. */
class Worker {
public:
    Worker() : thread_([this] { loop(); }) {}
    ~Worker() {
        {
            std::lock_guard<std::mutex> g(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    void post(std::function<void()> job) {
        {
            std::lock_guard<std::mutex> g(mutex_);
            jobs_.push_back(std::move(job));
        }
        cv_.notify_all();
    }
    size_t pending() {
        std::lock_guard<std::mutex> g(mutex_);
        return jobs_.size();
    }

private:
    void loop() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> g(mutex_);
                cv_.wait(g, [this] { return stop_ || !jobs_.empty(); });
                if (stop_) {
                    return;
                }
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            job();
        }
    }
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> jobs_;
    bool stop_ = false;
    std::thread thread_;
};

bool parseNumber(const wxString& text, unsigned long& out) {
    wxString t = text;
    t.Trim().Trim(false);
    if (t.StartsWith("$")) {
        return t.Mid(1).ToULong(&out, 16);
    }
    if (t.StartsWith("0x") || t.StartsWith("0X")) {
        return t.Mid(2).ToULong(&out, 16);
    }
    return t.ToULong(&out, 10);
}

wxString hex(unsigned long v, int digits) { return wxString::Format("$%0*lX", digits, v); }

/** A screen code as the character it shows (upper case set). */
char screenChar(uint8_t c) {
    c &= 0x7F;
    if (c == 0) return '@';
    if (c <= 26) return static_cast<char>('A' + c - 1);
    if (c >= 32 && c < 64) return static_cast<char>(c);
    if (c == 27) return '[';
    if (c == 29) return ']';
    return '.';
}

} // namespace

class MainFrame : public wxFrame {
public:
    MainFrame();

private:
    // ---- the worker side
    /** Run fn on the worker with the connection; errors go to the log. */
    void withM65(const wxString& what, std::function<void(Mega65&)> fn, bool attach = true);
    void log(const wxString& line);  // any thread

    // ---- connection
    void onDiscover(wxCommandEvent&);
    void onAttach(wxCommandEvent&);
    void onReset(wxCommandEvent&);
    // ---- memory
    void onRead(wxCommandEvent&);
    void onPage(int direction);
    void onBookmark(wxCommandEvent&);
    void onCellChanged(wxGridEvent&);
    void showMemory(uint32_t addr, const std::vector<uint8_t>& bytes);
    // ---- programs
    void onBrowse(wxCommandEvent&);
    void onLoad(wxCommandEvent&);
    void onRun(wxCommandEvent&);
    void onJump(wxCommandEvent&);
    void onCall(wxCommandEvent&);
    // ---- results
    void onExitStatus(wxCommandEvent&);
    void onScreenText(wxCommandEvent&);
    // ---- keyboard
    void onType(wxCommandEvent&);

    bool currentAddress(uint32_t& addr, size_t& len);
    bool loadPrg(Prg& prg);

    Worker worker_;
    std::unique_ptr<Mega65> m65_;  // worker thread only
    std::string m65Target_;        // worker thread only

    wxComboBox* target_;
    wxStaticText* status_;
    wxTextCtrl* addr_;
    wxChoice* length_;
    wxChoice* bookmarks_;
    wxGrid* grid_;
    uint32_t gridAddr_ = 0;
    wxTextCtrl* prgPath_;
    wxStaticText* prgInfo_;
    wxSpinCtrl* bootMs_;
    wxTextCtrl* callAddr_;
    wxTextCtrl* regIn_[4];
    wxStaticText* callResult_;
    wxStaticText* exitStatus_;
    wxTextCtrl* screenText_;
    wxTextCtrl* typeText_;
    wxCheckBox* typeReturn_;
    wxTextCtrl* log_;
};

MainFrame::MainFrame() : wxFrame(nullptr, wxID_ANY, "m65display: MEGA65 over Ethernet", wxDefaultPosition, wxSize(980, 760)) {
    auto* panel = new wxPanel(this);
    auto* top = new wxBoxSizer(wxVERTICAL);

    // Connection bar
    auto* bar = new wxBoxSizer(wxHORIZONTAL);
    bar->Add(new wxStaticText(panel, wxID_ANY, "MEGA65:"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    target_ = new wxComboBox(panel, wxID_ANY, "", wxDefaultPosition, wxSize(320, -1));
    if (const char* env = std::getenv("M65_TARGET")) {
        target_->SetValue(env);
    }
    target_->SetToolTip("IPv6 link-local address%interface, e.g. fe80::1234:56ff:fe78:9abc%eth0");
    bar->Add(target_, 0, wxALIGN_CENTER_VERTICAL);
    auto* discover = new wxButton(panel, wxID_ANY, "Discover");
    auto* attach = new wxButton(panel, wxID_ANY, "Attach");
    auto* reset = new wxButton(panel, wxID_ANY, "Reset to BASIC");
    attach->SetToolTip("Enter remote mode: stops the running program (its memory stays)");
    bar->Add(discover, 0, wxLEFT, 6);
    bar->Add(attach, 0, wxLEFT, 6);
    bar->Add(reset, 0, wxLEFT, 6);
    status_ = new wxStaticText(panel, wxID_ANY, "not connected");
    bar->Add(status_, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, 12);
    top->Add(bar, 0, wxEXPAND | wxALL, 8);
    discover->Bind(wxEVT_BUTTON, &MainFrame::onDiscover, this);
    attach->Bind(wxEVT_BUTTON, &MainFrame::onAttach, this);
    reset->Bind(wxEVT_BUTTON, &MainFrame::onReset, this);

    auto* book = new wxNotebook(panel, wxID_ANY);

    // ---- Memory page
    auto* mem = new wxPanel(book);
    auto* memSizer = new wxBoxSizer(wxVERTICAL);
    auto* memBar = new wxBoxSizer(wxHORIZONTAL);
    memBar->Add(new wxStaticText(mem, wxID_ANY, "Address:"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
    addr_ = new wxTextCtrl(mem, wxID_ANY, "$0800", wxDefaultPosition, wxSize(110, -1), wxTE_PROCESS_ENTER);
    addr_->SetToolTip("28-bit address: $FFD3000 is the VIC-IV, $FF80000 colour RAM, $40000 bank 4");
    memBar->Add(addr_, 0, wxALIGN_CENTER_VERTICAL);
    length_ = new wxChoice(mem, wxID_ANY);
    for (auto s : {"256", "1024", "4096", "16384"}) length_->Append(s);
    length_->SetSelection(1);
    memBar->Add(length_, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, 6);
    auto* read = new wxButton(mem, wxID_ANY, "Read");
    auto* prev = new wxButton(mem, wxID_ANY, "< Prev");
    auto* next = new wxButton(mem, wxID_ANY, "Next >");
    memBar->Add(read, 0, wxLEFT, 6);
    memBar->Add(prev, 0, wxLEFT, 6);
    memBar->Add(next, 0, wxLEFT, 2);
    bookmarks_ = new wxChoice(mem, wxID_ANY);
    for (auto s : {"Go to...", "Zero page $0000", "Screen (80 col) $0800", "BASIC program $2001", "Bank 1 $10000",
                   "Bank 4 $40000", "Colour RAM $FF80000", "VIC-IV $FFD3000", "SID $FFD3400", "CIA 1 $FFD3C00"}) {
        bookmarks_->Append(s);
    }
    bookmarks_->SetSelection(0);
    memBar->Add(bookmarks_, 0, wxLEFT, 12);
    memSizer->Add(memBar, 0, wxALL, 6);
    grid_ = new wxGrid(mem, wxID_ANY);
    grid_->CreateGrid(0, 17);
    grid_->SetDefaultCellFont(wxFont(wxFontInfo(10).Family(wxFONTFAMILY_TELETYPE)));
    grid_->SetLabelFont(wxFont(wxFontInfo(9).Family(wxFONTFAMILY_TELETYPE)));
    grid_->SetRowLabelSize(80);
    for (int c = 0; c < 16; ++c) {
        grid_->SetColLabelValue(c, wxString::Format("%X", c));
        grid_->SetColSize(c, 30);
    }
    grid_->SetColLabelValue(16, "ASCII");
    grid_->SetColSize(16, 160);
    memSizer->Add(grid_, 1, wxEXPAND | wxALL, 6);
    memSizer->Add(new wxStaticText(mem, wxID_ANY, "Edit a byte (hex) to write it."), 0, wxLEFT | wxBOTTOM, 6);
    mem->SetSizer(memSizer);
    book->AddPage(mem, "Memory");
    read->Bind(wxEVT_BUTTON, &MainFrame::onRead, this);
    addr_->Bind(wxEVT_TEXT_ENTER, &MainFrame::onRead, this);
    prev->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { onPage(-1); });
    next->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { onPage(1); });
    bookmarks_->Bind(wxEVT_CHOICE, &MainFrame::onBookmark, this);
    grid_->Bind(wxEVT_GRID_CELL_CHANGED, &MainFrame::onCellChanged, this);

    // ---- Program page
    auto* prog = new wxPanel(book);
    auto* progSizer = new wxBoxSizer(wxVERTICAL);
    auto* fileRow = new wxBoxSizer(wxHORIZONTAL);
    prgPath_ = new wxTextCtrl(prog, wxID_ANY, "");
    auto* browse = new wxButton(prog, wxID_ANY, "Browse...");
    fileRow->Add(new wxStaticText(prog, wxID_ANY, "Program (.prg):"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    fileRow->Add(prgPath_, 1, wxALIGN_CENTER_VERTICAL);
    fileRow->Add(browse, 0, wxLEFT, 6);
    progSizer->Add(fileRow, 0, wxEXPAND | wxALL, 8);
    prgInfo_ = new wxStaticText(prog, wxID_ANY, "No program chosen.");
    progSizer->Add(prgInfo_, 0, wxLEFT | wxBOTTOM, 8);
    auto* runRow = new wxBoxSizer(wxHORIZONTAL);
    auto* load = new wxButton(prog, wxID_ANY, "Load");
    auto* run = new wxButton(prog, wxID_ANY, "Load && Run");
    auto* jump = new wxButton(prog, wxID_ANY, "Load && Jump");
    run->SetToolTip("Load, reset to BASIC 65, then type SYS <addr> (or RUN) on the MEGA65's keyboard");
    jump->SetToolTip("Load and jump to the SYS address directly (no ROM reset)");
    bootMs_ = new wxSpinCtrl(prog, wxID_ANY, "3500", wxDefaultPosition, wxSize(110, -1), wxSP_ARROW_KEYS, 500, 20000, 3500);
    runRow->Add(load);
    runRow->Add(run, 0, wxLEFT, 6);
    runRow->Add(jump, 0, wxLEFT, 6);
    runRow->Add(new wxStaticText(prog, wxID_ANY, "Boot wait (ms):"), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 18);
    runRow->Add(bootMs_, 0, wxLEFT, 6);
    progSizer->Add(runRow, 0, wxLEFT | wxBOTTOM, 8);

    auto* callBox = new wxStaticBoxSizer(wxVERTICAL, prog, "Call a routine in remote mode (JSR ... RTS)");
    auto* callRow = new wxBoxSizer(wxHORIZONTAL);
    callAddr_ = new wxTextCtrl(callBox->GetStaticBox(), wxID_ANY, "$C000", wxDefaultPosition, wxSize(80, -1));
    callRow->Add(new wxStaticText(callBox->GetStaticBox(), wxID_ANY, "Address:"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
    callRow->Add(callAddr_);
    const char* names[4] = {"A", "X", "Y", "Z"};
    for (int i = 0; i < 4; ++i) {
        regIn_[i] = new wxTextCtrl(callBox->GetStaticBox(), wxID_ANY, "$00", wxDefaultPosition, wxSize(50, -1));
        callRow->Add(new wxStaticText(callBox->GetStaticBox(), wxID_ANY, names[i]), 0,
                     wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, 4);
        callRow->Add(regIn_[i]);
    }
    auto* call = new wxButton(callBox->GetStaticBox(), wxID_ANY, "Call");
    callRow->Add(call, 0, wxLEFT, 10);
    callBox->Add(callRow, 0, wxALL, 4);
    callResult_ = new wxStaticText(callBox->GetStaticBox(), wxID_ANY, "");
    callResult_->SetFont(wxFont(wxFontInfo(10).Family(wxFONTFAMILY_TELETYPE)));
    callBox->Add(callResult_, 0, wxALL, 4);
    progSizer->Add(callBox, 0, wxEXPAND | wxALL, 8);

    auto* resBox = new wxStaticBoxSizer(wxVERTICAL, prog, "Results (attaches: a running program stops)");
    auto* resRow = new wxBoxSizer(wxHORIZONTAL);
    auto* exitBtn = new wxButton(resBox->GetStaticBox(), wxID_ANY, "Exit status ($FD/$FE)");
    exitBtn->SetToolTip("cc45's crt0 leaves main's return value here; $FFFF: the program has not ended");
    auto* scrBtn = new wxButton(resBox->GetStaticBox(), wxID_ANY, "Screen text");
    exitStatus_ = new wxStaticText(resBox->GetStaticBox(), wxID_ANY, "");
    resRow->Add(exitBtn);
    resRow->Add(exitStatus_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    resRow->Add(scrBtn, 0, wxLEFT, 24);
    resBox->Add(resRow, 0, wxALL, 4);
    screenText_ = new wxTextCtrl(resBox->GetStaticBox(), wxID_ANY, "", wxDefaultPosition, wxSize(-1, 200),
                                 wxTE_MULTILINE | wxTE_READONLY | wxHSCROLL);
    screenText_->SetFont(wxFont(wxFontInfo(9).Family(wxFONTFAMILY_TELETYPE)));
    resBox->Add(screenText_, 1, wxEXPAND | wxALL, 4);
    progSizer->Add(resBox, 1, wxEXPAND | wxALL, 8);
    prog->SetSizer(progSizer);
    book->AddPage(prog, "Programs");
    browse->Bind(wxEVT_BUTTON, &MainFrame::onBrowse, this);
    load->Bind(wxEVT_BUTTON, &MainFrame::onLoad, this);
    run->Bind(wxEVT_BUTTON, &MainFrame::onRun, this);
    jump->Bind(wxEVT_BUTTON, &MainFrame::onJump, this);
    call->Bind(wxEVT_BUTTON, &MainFrame::onCall, this);
    exitBtn->Bind(wxEVT_BUTTON, &MainFrame::onExitStatus, this);
    scrBtn->Bind(wxEVT_BUTTON, &MainFrame::onScreenText, this);

    // ---- Keyboard page
    auto* kb = new wxPanel(book);
    auto* kbSizer = new wxBoxSizer(wxVERTICAL);
    kbSizer->Add(new wxStaticText(kb, wxID_ANY,
                                  "Type on the MEGA65 through its Ethernet keyboard input (works while a program runs; "
                                  "letters are typed unshifted)."),
                 0, wxALL, 8);
    auto* kbRow = new wxBoxSizer(wxHORIZONTAL);
    typeText_ = new wxTextCtrl(kb, wxID_ANY, "LIST", wxDefaultPosition, wxDefaultSize, wxTE_PROCESS_ENTER);
    typeReturn_ = new wxCheckBox(kb, wxID_ANY, "then RETURN");
    typeReturn_->SetValue(true);
    auto* type = new wxButton(kb, wxID_ANY, "Type");
    kbRow->Add(typeText_, 1);
    kbRow->Add(typeReturn_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    kbRow->Add(type, 0, wxLEFT, 8);
    kbSizer->Add(kbRow, 0, wxEXPAND | wxLEFT | wxRIGHT, 8);
    kb->SetSizer(kbSizer);
    book->AddPage(kb, "Keyboard");
    type->Bind(wxEVT_BUTTON, &MainFrame::onType, this);
    typeText_->Bind(wxEVT_TEXT_ENTER, &MainFrame::onType, this);

    top->Add(book, 1, wxEXPAND | wxLEFT | wxRIGHT, 8);
    log_ = new wxTextCtrl(panel, wxID_ANY, "", wxDefaultPosition, wxSize(-1, 130), wxTE_MULTILINE | wxTE_READONLY);
    log_->SetFont(wxFont(wxFontInfo(9).Family(wxFONTFAMILY_TELETYPE)));
    top->Add(log_, 0, wxEXPAND | wxALL, 8);
    panel->SetSizer(top);

    log("Needs the MEGA65 in Ethernet remote mode: DIP switch 2 on, armed with SHIFT+POUND.");
}

void MainFrame::log(const wxString& line) {
    CallAfter([this, line] {
        log_->AppendText(wxDateTime::Now().FormatISOTime() + "  " + line + "\n");
    });
}

void MainFrame::withM65(const wxString& what, std::function<void(Mega65&)> fn, bool attach) {
    std::string target = target_->GetValue().ToStdString();
    status_->SetLabel(what + "...");
    worker_.post([this, what, fn, attach, target] {
        try {
            if (target.empty()) {
                throw Error("no MEGA65 chosen: Discover, or type address%interface");
            }
            if (!m65_ || m65Target_ != target) {
                Options opt;
                opt.log = [this](LogLevel l, const std::string& m) {
                    if (l != LogLevel::Debug) log(m);
                };
                m65_ = std::make_unique<Mega65>(Target::parse(target), opt);
                m65Target_ = target;
            }
            if (attach) {
                m65_->attach();
            }
            fn(*m65_);
            CallAfter([this, what] { status_->SetLabel(what + ": done"); });
        } catch (const std::exception& e) {
            wxString msg = what + ": " + e.what();
            log(msg);
            CallAfter([this, msg] { status_->SetLabel(msg); });
        }
    });
}

void MainFrame::onDiscover(wxCommandEvent&) {
    status_->SetLabel("listening for MEGA65s...");
    worker_.post([this] {
        try {
            auto found = discover(4000, false);
            CallAfter([this, found] {
                target_->Clear();
                for (auto& t : found) target_->Append(t.toString());
                if (!found.empty()) {
                    target_->SetValue(found[0].toString());
                    status_->SetLabel(wxString::Format("found %zu MEGA65", found.size()));
                } else {
                    status_->SetLabel("none found (is remote mode armed?)");
                }
            });
        } catch (const std::exception& e) {
            log(wxString("discover: ") + e.what());
        }
    });
}

void MainFrame::onAttach(wxCommandEvent&) {
    withM65("attach", [this](Mega65&) { log("remote mode: ETHLOAD answers"); });
}

void MainFrame::onReset(wxCommandEvent&) {
    withM65("reset", [](Mega65& m) { m.reset(); });
}

// ---------------------------------------------------------------- memory

bool MainFrame::currentAddress(uint32_t& addr, size_t& len) {
    unsigned long a;
    if (!parseNumber(addr_->GetValue(), a) || a > 0xFFFFFFF) {
        status_->SetLabel("not an address: " + addr_->GetValue());
        return false;
    }
    unsigned long l = 1024;
    length_->GetStringSelection().ToULong(&l);
    addr = static_cast<uint32_t>(a);
    len = l;
    return true;
}

void MainFrame::onRead(wxCommandEvent&) {
    uint32_t addr;
    size_t len;
    if (!currentAddress(addr, len)) return;
    withM65("read " + hex(addr, 7), [this, addr, len](Mega65& m) {
        auto bytes = m.read(addr, len);
        CallAfter([this, addr, bytes] { showMemory(addr, bytes); });
    });
}

void MainFrame::onPage(int direction) {
    uint32_t addr;
    size_t len;
    if (!currentAddress(addr, len)) return;
    long long a = static_cast<long long>(addr) + direction * static_cast<long long>(len);
    a = std::max(0LL, std::min(a, 0xFFFFFFFLL));
    addr_->SetValue(hex(static_cast<unsigned long>(a), 4));
    wxCommandEvent e;
    onRead(e);
}

void MainFrame::onBookmark(wxCommandEvent&) {
    wxString s = bookmarks_->GetStringSelection();
    int dollar = s.Find('$');
    if (dollar == wxNOT_FOUND) return;
    addr_->SetValue(s.Mid(dollar));
    bookmarks_->SetSelection(0);
    wxCommandEvent e;
    onRead(e);
}

void MainFrame::showMemory(uint32_t addr, const std::vector<uint8_t>& bytes) {
    gridAddr_ = addr;
    int rows = static_cast<int>((bytes.size() + 15) / 16);
    if (grid_->GetNumberRows() > 0) grid_->DeleteRows(0, grid_->GetNumberRows());
    grid_->AppendRows(rows);
    for (int r = 0; r < rows; ++r) {
        grid_->SetRowLabelValue(r, wxString::Format("%07X", addr + r * 16));
        wxString ascii;
        for (int c = 0; c < 16; ++c) {
            size_t i = r * 16 + c;
            if (i >= bytes.size()) {
                grid_->SetReadOnly(r, c);
                continue;
            }
            grid_->SetCellValue(r, c, wxString::Format("%02X", bytes[i]));
            ascii += (bytes[i] >= 32 && bytes[i] < 127) ? wxUniChar(bytes[i]) : wxUniChar('.');
        }
        grid_->SetCellValue(r, 16, ascii);
        grid_->SetReadOnly(r, 16);
    }
}

void MainFrame::onCellChanged(wxGridEvent& e) {
    int r = e.GetRow(), c = e.GetCol();
    unsigned long v;
    if (c >= 16 || !grid_->GetCellValue(r, c).ToULong(&v, 16) || v > 0xFF) {
        status_->SetLabel("a byte is two hex digits");
        return;
    }
    uint32_t addr = gridAddr_ + r * 16 + c;
    grid_->SetCellValue(r, c, wxString::Format("%02X", unsigned(v)));
    withM65("write " + hex(addr, 7), [addr, v](Mega65& m) {
        uint8_t b = static_cast<uint8_t>(v);
        m.write(addr, &b, 1);
    });
}

// ---------------------------------------------------------------- programs

bool MainFrame::loadPrg(Prg& prg) {
    try {
        prg = Prg::fromFile(prgPath_->GetValue().ToStdString());
        auto sys = prg.sysAddress();
        prgInfo_->SetLabel(wxString::Format("Loads at %s, %zu bytes (%s mode)%s", hex(prg.loadAddress, 4),
                                            prg.body.size(), prg.isMega65() ? "MEGA65" : "C64 / other",
                                            sys ? wxString::Format(", starts with SYS %u", unsigned(*sys))
                                                : wxString(", no SYS line: started with RUN")));
        return true;
    } catch (const std::exception& e) {
        prgInfo_->SetLabel(e.what());
        return false;
    }
}

void MainFrame::onBrowse(wxCommandEvent&) {
    wxFileDialog dlg(this, "Program to send", "", "", "Programs (*.prg)|*.prg|All files|*",
                     wxFD_OPEN | wxFD_FILE_MUST_EXIST);
    if (dlg.ShowModal() == wxID_OK) {
        prgPath_->SetValue(dlg.GetPath());
        Prg p;
        loadPrg(p);
    }
}

void MainFrame::onLoad(wxCommandEvent&) {
    Prg prg;
    if (!loadPrg(prg)) return;
    withM65("load", [prg](Mega65& m) { m.load(prg); });
}

void MainFrame::onRun(wxCommandEvent&) {
    Prg prg;
    if (!loadPrg(prg)) return;
    RunOptions run;
    run.bootMs = bootMs_->GetValue();
    withM65("run", [prg, run](Mega65& m) { m.run(prg, run); });
}

void MainFrame::onJump(wxCommandEvent&) {
    Prg prg;
    if (!loadPrg(prg)) return;
    RunOptions run;
    run.reset = false;
    withM65("jump", [prg, run](Mega65& m) { m.run(prg, run); });
}

void MainFrame::onCall(wxCommandEvent&) {
    unsigned long a, v[4];
    if (!parseNumber(callAddr_->GetValue(), a) || a > 0xFFFF) {
        status_->SetLabel("the routine's address is 16 bits");
        return;
    }
    Registers in;
    uint8_t* r[4] = {&in.a, &in.x, &in.y, &in.z};
    for (int i = 0; i < 4; ++i) {
        if (!parseNumber(regIn_[i]->GetValue(), v[i]) || v[i] > 0xFF) {
            status_->SetLabel("registers are bytes");
            return;
        }
        *r[i] = static_cast<uint8_t>(v[i]);
    }
    withM65("call " + hex(a, 4), [this, a, in](Mega65& m) {
        Registers out = m.call(static_cast<uint16_t>(a), in);
        wxString text = wxString::Format("A=%02X X=%02X Y=%02X Z=%02X P=%02X B=%02X SP=%04X", out.a, out.x, out.y,
                                         out.z, out.p, out.b, out.sp);
        CallAfter([this, text] { callResult_->SetLabel(text); });
    });
}

void MainFrame::onExitStatus(wxCommandEvent&) {
    withM65("exit status", [this](Mega65& m) {
        auto b = m.read(0xFD, 2);
        unsigned v = b[0] | (b[1] << 8);
        wxString text = v == 0xFFFF   ? wxString("$FFFF: the program has not returned (or is not a cc45 program)")
                        : v == 0xFFFE ? wxString("$FFFE: abort()")
                                      : wxString::Format("%u ($%04X)", v, v);
        CallAfter([this, text] { exitStatus_->SetLabel(text); });
    });
}

void MainFrame::onScreenText(wxCommandEvent&) {
    withM65("screen text", [this](Mega65& m) {
        // Where the VIC-IV fetches the screen, and how wide its rows are.
        auto vic = m.read(0xFFD3058, 12);
        unsigned lineStep = vic[0] | (vic[1] << 8);
        unsigned cols = vic[6];
        uint32_t screen = vic[8] | (vic[9] << 8) | (vic[10] << 16) | ((vic[11] & 0x0F) << 24);
        if (cols == 0 || cols > 100 || lineStep < cols) {
            cols = 80;
            lineStep = 80;
        }
        auto bytes = m.read(screen, lineStep * 25);
        wxString text;
        for (unsigned r = 0; r < 25; ++r) {
            wxString line;
            for (unsigned c = 0; c < cols; ++c) line += screenChar(bytes[r * lineStep + c]);
            line.Trim();
            text += line + "\n";
        }
        CallAfter([this, text] { screenText_->SetValue(text); });
    });
}

// ---------------------------------------------------------------- keyboard

void MainFrame::onType(wxCommandEvent&) {
    std::string text = typeText_->GetValue().ToStdString();
    if (typeReturn_->GetValue()) text += "\r";
    withM65("type", [text](Mega65& m) { m.typeText(text); }, false);
}

class App : public wxApp {
public:
    bool OnInit() override {
        (new MainFrame())->Show();
        return true;
    }
};

wxIMPLEMENT_APP(App);
