//go:build windows

// SPDX-License-Identifier: GPL-2.0-or-later
package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"syscall"
	"unsafe"
)

// Win32 window/control styles, messages and system colors.
const (
	wsOverlapped   = 0x00000000
	wsCaption      = 0x00C00000
	wsSysMenu      = 0x00080000
	wsMinimizeBox  = 0x00020000
	wsVisible      = 0x10000000
	wsChild        = 0x40000000
	wsTabStop      = 0x00010000
	wsExClientEdge = 0x00000200
	wsExControlPar = 0x00010000

	esAutoHScroll = 0x0080
	esPassword    = 0x0020

	bsPushButton    = 0x00000000
	bsDefPushButton = 0x00000001
	bsAutoCheckBox  = 0x00000003
	bmGetCheck      = 0x00F0
	bmSetCheck      = 0x00F1
	bstChecked      = 1

	wmCreate     = 0x0001
	wmDestroy    = 0x0002
	wmClose      = 0x0010
	wmSetFont    = 0x0030
	wmCommand    = 0x0111
	wmCtlClrStat = 0x0138
	wmCtlClrBtn  = 0x0135

	colorBtnFace = 15
	idcArrow     = 32512
	swShow       = 5
	mbOK         = 0x00000000
	mbIconErr    = 0x00000010

	smCxScreen = 0
	smCyScreen = 1

	fwNormal     = 400
	fwSemiBold   = 600
	defaultChSet = 1
	transparent  = 1
)

// Main window client size (the control layout below assumes exactly this).
const (
	winWidth  = 472
	winHeight = 422
)

// Control IDs used by the main window.
const (
	idAddr        = 101
	idUser        = 102
	idPass        = 103
	idMultiMon    = 104
	idClipboard   = 105
	idAudio       = 106
	idRemember    = 107
	idFullscreen  = 108
	idDynRes      = 109
	idConnectBtn  = 201
	idSaveBtn     = 202
	idStatusLabel = 301
)

const appClassName = "VoyagerRDPWindow"

// winClassName is kept for the whole process lifetime: the registered window
// class must stay valid while the window exists.
var winClassName = u16(appClassName)

type wndClassExW struct {
	CbSize        uint32
	Style         uint32
	LpfnWndProc   uintptr
	CbClsExtra    int32
	CbWndExtra    int32
	HInstance     syscall.Handle
	HIcon         syscall.Handle
	HCursor       syscall.Handle
	HbrBackground syscall.Handle
	LpszMenuName  *uint16
	LpszClassName *uint16
	HIconSm       syscall.Handle
}

type point struct{ X, Y int32 }

type msg struct {
	Hwnd    syscall.Handle
	Message uint32
	WParam  uintptr
	LParam  uintptr
	Time    uint32
	Pt      point
}

var (
	user32   = syscall.NewLazyDLL("user32.dll")
	kernel32 = syscall.NewLazyDLL("kernel32.dll")
	gdi32    = syscall.NewLazyDLL("gdi32.dll")

	pGetModuleHandleW  = kernel32.NewProc("GetModuleHandleW")
	pGetUserDefaultUI  = kernel32.NewProc("GetUserDefaultUILanguage")
	pRegisterClassExW  = user32.NewProc("RegisterClassExW")
	pCreateWindowExW   = user32.NewProc("CreateWindowExW")
	pDefWindowProcW    = user32.NewProc("DefWindowProcW")
	pGetMessageW       = user32.NewProc("GetMessageW")
	pTranslateMessage  = user32.NewProc("TranslateMessage")
	pDispatchMessageW  = user32.NewProc("DispatchMessageW")
	pIsDialogMessageW  = user32.NewProc("IsDialogMessageW")
	pPostQuitMessage   = user32.NewProc("PostQuitMessage")
	pShowWindow        = user32.NewProc("ShowWindow")
	pUpdateWindow      = user32.NewProc("UpdateWindow")
	pLoadCursorW       = user32.NewProc("LoadCursorW")
	pGetSystemMetrics  = user32.NewProc("GetSystemMetrics")
	pSendMessageW      = user32.NewProc("SendMessageW")
	pGetWindowTextLenW = user32.NewProc("GetWindowTextLengthW")
	pGetWindowTextW    = user32.NewProc("GetWindowTextW")
	pSetWindowTextW    = user32.NewProc("SetWindowTextW")
	pMessageBoxW       = user32.NewProc("MessageBoxW")
	pSetDpiCtx         = user32.NewProc("SetProcessDpiAwarenessContext")
	pGetSysColorBrush  = user32.NewProc("GetSysColorBrush")
	pCreateFontW       = gdi32.NewProc("CreateFontW")
	pDeleteObject      = gdi32.NewProc("DeleteObject")
	pSetBkMode         = gdi32.NewProc("SetBkMode")
)

type uiStrings struct {
	title, subtitle, addr, user, pass string
	multimon, clipboard, audio        string
	remember, fullscreen, dynres      string
	connect, save, saved              string
	errAddr, errUser, errMstsc        string
	launching, ready                  string
}

func detectStrings() uiStrings {
	lang, _, _ := pGetUserDefaultUI.Call()
	isRu := (lang & 0x3FF) == 0x19 // LANG_RUSSIAN
	if isRu {
		return uiStrings{
			title:      "VoyagerRDP",
			subtitle:   "Подключение к Linux (KDE Wayland) · H.264 / 2 монитора",
			addr:       "Адрес сервера (IP:порт):",
			user:       "Логин:",
			pass:       "Пароль:",
			multimon:   "Все мониторы (2+ экрана сразу)",
			clipboard:  "Общий буфер обмена",
			audio:      "Передавать звук",
			remember:   "Запомнить пароль (в Диспетчере учётных данных Windows)",
			fullscreen: "На весь экран",
			dynres:     "Динамическое разрешение",
			connect:    "Подключиться",
			save:       "Сохранить",
			saved:      "Настройки сохранены.",
			errAddr:    "Укажи адрес сервера (например, 192.168.1.10:3391).",
			errUser:    "Укажи логин.",
			errMstsc:   "Не найден mstsc.exe в системе.",
			launching:  "Запуск подключения...",
			ready:      "Готово к подключению (реестр Windows менять не нужно).",
		}
	}
	return uiStrings{
		title:      "VoyagerRDP",
		subtitle:   "Connect to Linux (KDE Wayland) · H.264 / Dual Monitor",
		addr:       "Server address (IP:port):",
		user:       "Username:",
		pass:       "Password:",
		multimon:   "Use all monitors (2+ screens)",
		clipboard:  "Share clipboard",
		audio:      "Redirect audio",
		remember:   "Remember password (Windows Credential Manager)",
		fullscreen: "Full screen",
		dynres:     "Dynamic resolution",
		connect:    "Connect",
		save:       "Save",
		saved:      "Settings saved.",
		errAddr:    "Enter server address (e.g. 192.168.1.10:3391).",
		errUser:    "Enter username.",
		errMstsc:   "mstsc.exe not found on this system.",
		launching:  "Launching connection...",
		ready:      "Ready (no Windows registry tweaks required).",
	}
}

var (
	mainHwnd   syscall.Handle
	hInst      syscall.Handle
	fontNormal syscall.Handle
	fontTitle  syscall.Handle
	fontBold   syscall.Handle
	bgBrush    syscall.Handle
	txt        uiStrings
	cfg        Config

	hAddr, hUser, hPass       syscall.Handle
	hMultiMon, hClip, hAudio  syscall.Handle
	hRemember, hFull, hDynRes syscall.Handle
	hStatus                   syscall.Handle
)

func u16(s string) *uint16 {
	p, _ := syscall.UTF16PtrFromString(s)
	return p
}

func makeFont(height int32, weight int32) syscall.Handle {
	r, _, _ := pCreateFontW.Call(
		uintptr(height), 0, 0, 0, uintptr(weight),
		0, 0, 0, defaultChSet, 0, 0, 5, 0,
		uintptr(unsafe.Pointer(u16("Segoe UI"))),
	)
	return syscall.Handle(r)
}

func setFont(h, f syscall.Handle) {
	pSendMessageW.Call(uintptr(h), wmSetFont, uintptr(f), 1)
}

func createCtrl(exStyle uint32, cls, text string, style uint32, x, y, w, h int32, id int32, f syscall.Handle) syscall.Handle {
	r, _, _ := pCreateWindowExW.Call(
		uintptr(exStyle),
		uintptr(unsafe.Pointer(u16(cls))),
		uintptr(unsafe.Pointer(u16(text))),
		uintptr(wsChild|wsVisible|style),
		uintptr(x), uintptr(y), uintptr(w), uintptr(h),
		uintptr(mainHwnd), uintptr(id), uintptr(hInst), 0,
	)
	ch := syscall.Handle(r)
	if ch != 0 && f != 0 {
		setFont(ch, f)
	}
	return ch
}

// createLabel is a STATIC text control without an ID.
func createLabel(text string, x, y, w, h int32, f syscall.Handle) syscall.Handle {
	return createCtrl(0, "STATIC", text, 0, x, y, w, h, 0, f)
}

// createCheckBox is an auto-checkbox button with the layout's fixed 22 px row height.
func createCheckBox(text string, x, y, w int32, id int32, f syscall.Handle) syscall.Handle {
	return createCtrl(0, "BUTTON", text, wsTabStop|bsAutoCheckBox, x, y, w, 22, id, f)
}

func getText(h syscall.Handle) string {
	n, _, _ := pGetWindowTextLenW.Call(uintptr(h))
	buf := make([]uint16, n+2)
	pGetWindowTextW.Call(uintptr(h), uintptr(unsafe.Pointer(&buf[0])), n+1)
	return syscall.UTF16ToString(buf)
}

func getTextAndClear(h syscall.Handle) string {
	n, _, _ := pGetWindowTextLenW.Call(uintptr(h))
	buf := make([]uint16, n+2)
	pGetWindowTextW.Call(uintptr(h), uintptr(unsafe.Pointer(&buf[0])), n+1)
	s := syscall.UTF16ToString(buf)
	clear(buf)
	return s
}

func setText(h syscall.Handle, s string) {
	pSetWindowTextW.Call(uintptr(h), uintptr(unsafe.Pointer(u16(s))))
}

func getChecked(h syscall.Handle) bool {
	r, _, _ := pSendMessageW.Call(uintptr(h), bmGetCheck, 0, 0)
	return r == bstChecked
}

func setChecked(h syscall.Handle, v bool) {
	val := uintptr(0)
	if v {
		val = bstChecked
	}
	pSendMessageW.Call(uintptr(h), bmSetCheck, val, 0)
}

func msgBox(text string, flags uint32) {
	pMessageBoxW.Call(uintptr(mainHwnd), uintptr(unsafe.Pointer(u16(text))), uintptr(unsafe.Pointer(u16(txt.title))), uintptr(flags))
}

func readForm() (Config, string) {
	c := Config{
		Address:      strings.TrimSpace(getText(hAddr)),
		Username:     strings.TrimSpace(getText(hUser)),
		MultiMonitor: getChecked(hMultiMon),
		Clipboard:    getChecked(hClip),
		Audio:        getChecked(hAudio),
		RememberPass: getChecked(hRemember),
		Fullscreen:   getChecked(hFull),
		DynamicRes:   getChecked(hDynRes),
		AutoConnect:  cfg.AutoConnect,
	}
	return c, getTextAndClear(hPass)
}

func doSave() {
	c, pass := readForm()
	cfg = c
	if err := saveConfig(c); err != nil {
		msgBox(err.Error(), mbOK|mbIconErr)
		return
	}
	if host, _, _ := splitHostPort(c.Address); host != "" {
		if c.RememberPass && pass != "" {
			if err := credSave(host, c.Username, pass, credPersistLocalMachine); err != nil {
				msgBox(err.Error(), mbOK|mbIconErr)
				return
			}
		} else if !c.RememberPass {
			credDelete(host)
		}
	}
	setText(hStatus, txt.saved)
}

func doConnect() {
	c, pass := readForm()
	host, _, cleanAddr := splitHostPort(c.Address)
	if host == "" {
		msgBox(txt.errAddr, mbOK|mbIconErr)
		return
	}
	if c.Username == "" || hasControlChars(c.Username) {
		msgBox(txt.errUser, mbOK|mbIconErr)
		return
	}
	var mstsc string
	winDir := os.Getenv("WINDIR")
	if winDir == "" {
		winDir = `C:\Windows`
	}
	cand := filepath.Join(winDir, "System32", "mstsc.exe")
	if _, stErr := os.Stat(cand); stErr == nil {
		mstsc = cand
	} else {
		var err error
		mstsc, err = exec.LookPath("mstsc.exe")
		if err != nil {
			msgBox(txt.errMstsc, mbOK|mbIconErr)
			return
		}
	}

	cfg = c
	if err := saveConfig(c); err != nil {
		msgBox(err.Error(), mbOK|mbIconErr)
		return
	}
	savedTransient := false
	if pass != "" {
		persist := uint32(credPersistSession)
		if c.RememberPass {
			persist = credPersistLocalMachine
		} else {
			savedTransient = true
		}
		if err := credSave(host, c.Username, pass, persist); err != nil {
			msgBox(err.Error(), mbOK|mbIconErr)
			return
		}
	}

	f, err := os.CreateTemp("", "voyagerrdp-*.rdp")
	if err != nil {
		msgBox(err.Error(), mbOK|mbIconErr)
		return
	}
	rdpFile := f.Name()
	if err := f.Chmod(0o600); err != nil {
		_ = f.Close()
		_ = os.Remove(rdpFile)
		msgBox(err.Error(), mbOK|mbIconErr)
		return
	}
	if _, err := f.WriteString(buildRDP(c, cleanAddr)); err != nil {
		_ = f.Close()
		_ = os.Remove(rdpFile)
		msgBox(err.Error(), mbOK|mbIconErr)
		return
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(rdpFile)
		msgBox(err.Error(), mbOK|mbIconErr)
		return
	}

	setText(hStatus, txt.launching)
	cmd := exec.Command(mstsc, rdpFile)
	if err := cmd.Start(); err != nil {
		_ = os.Remove(rdpFile)
		if savedTransient {
			credDelete(host)
		}
		msgBox(err.Error(), mbOK|mbIconErr)
		return
	}

	go func() {
		// Clean up temp .rdp and transient credential only after mstsc exits (never race slow launches).
		_ = cmd.Wait()
		_ = os.Remove(rdpFile)
		if savedTransient {
			credDelete(host)
		}
	}()
	setText(hStatus, txt.ready)
}

// prefillCredentials fills the form from Windows Credential Manager.
func prefillCredentials() {
	host, _, _ := splitHostPort(cfg.Address)
	if host == "" || !cfg.RememberPass {
		return
	}
	u, p, ok := credLoad(host)
	if !ok {
		return
	}
	if cfg.Username == "" && u != "" {
		setText(hUser, u)
	}
	if p != "" && (cfg.Username == "" || strings.EqualFold(cfg.Username, u)) {
		setText(hPass, p)
	}
}

// createUI builds all controls of the main window (called from WM_CREATE).
func createUI() {
	fontTitle = makeFont(-20, fwSemiBold)
	fontBold = makeFont(-13, fwSemiBold)
	fontNormal = makeFont(-13, fwNormal)

	// Header.
	createLabel(txt.title, 22, 16, 400, 28, fontTitle)
	createLabel(txt.subtitle, 22, 46, 420, 20, fontNormal)

	// Server address.
	createLabel(txt.addr, 22, 78, 300, 18, fontBold)
	hAddr = createCtrl(wsExClientEdge, "EDIT", cfg.Address, wsTabStop|esAutoHScroll, 22, 98, 412, 26, idAddr, fontNormal)

	// Credentials.
	createLabel(txt.user, 22, 134, 195, 18, fontBold)
	hUser = createCtrl(wsExClientEdge, "EDIT", cfg.Username, wsTabStop|esAutoHScroll, 22, 154, 198, 26, idUser, fontNormal)
	createLabel(txt.pass, 236, 134, 198, 18, fontBold)
	hPass = createCtrl(wsExClientEdge, "EDIT", "", wsTabStop|esAutoHScroll|esPassword, 236, 154, 198, 26, idPass, fontNormal)

	// Session options.
	hMultiMon = createCheckBox(txt.multimon, 22, 194, 240, idMultiMon, fontNormal)
	hFull = createCheckBox(txt.fullscreen, 270, 194, 164, idFullscreen, fontNormal)
	hClip = createCheckBox(txt.clipboard, 22, 220, 240, idClipboard, fontNormal)
	hDynRes = createCheckBox(txt.dynres, 270, 220, 180, idDynRes, fontNormal)
	hAudio = createCheckBox(txt.audio, 22, 246, 240, idAudio, fontNormal)
	hRemember = createCheckBox(txt.remember, 22, 274, 412, idRemember, fontNormal)

	setChecked(hMultiMon, cfg.MultiMonitor)
	setChecked(hFull, cfg.Fullscreen)
	setChecked(hClip, cfg.Clipboard)
	setChecked(hDynRes, cfg.DynamicRes)
	setChecked(hAudio, cfg.Audio)
	setChecked(hRemember, cfg.RememberPass)

	prefillCredentials()

	// Actions and status line.
	createCtrl(0, "BUTTON", txt.connect, wsTabStop|bsDefPushButton, 22, 312, 290, 34, idConnectBtn, fontBold)
	createCtrl(0, "BUTTON", txt.save, wsTabStop|bsPushButton, 324, 312, 110, 34, idSaveBtn, fontNormal)
	hStatus = createCtrl(0, "STATIC", txt.ready, 0, 22, 356, 412, 20, idStatusLabel, fontNormal)
}

// handleCommand dispatches WM_COMMAND notifications; false means "not ours".
func handleCommand(id int) bool {
	switch id {
	case idConnectBtn:
		doConnect()
	case idSaveBtn:
		doSave()
	default:
		return false
	}
	return true
}

func wndProc(hwnd syscall.Handle, message uint32, wParam, lParam uintptr) uintptr {
	switch message {
	case wmCreate:
		mainHwnd = hwnd
		createUI()
		return 0
	case wmCtlClrStat, wmCtlClrBtn:
		pSetBkMode.Call(wParam, transparent)
		return uintptr(bgBrush)
	case wmCommand:
		if (wParam>>16) == 0 && handleCommand(int(wParam&0xFFFF)) {
			return 0
		}
	case wmDestroy:
		for _, f := range []*syscall.Handle{&fontTitle, &fontBold, &fontNormal} {
			if *f != 0 {
				pDeleteObject.Call(uintptr(*f))
				*f = 0
			}
		}
		pPostQuitMessage.Call(0)
		return 0
	}
	r, _, _ := pDefWindowProcW.Call(uintptr(hwnd), uintptr(message), wParam, lParam)
	return r
}

func enableDPIAwareness() {
	if pSetDpiCtx.Find() == nil {
		pSetDpiCtx.Call(^uintptr(3)) // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
	}
}

// applyCLIOverrides allows pre-fill via CLI: VoyagerRDP.exe --host 192.168.1.20:3395 --user tester
func applyCLIOverrides(args []string) {
	for i := 0; i < len(args); i++ {
		switch {
		case args[i] == "--host" && i+1 < len(args):
			cfg.Address = args[i+1]
			i++
		case args[i] == "--user" && i+1 < len(args):
			cfg.Username = args[i+1]
			i++
		}
	}
}

func initInstance() {
	hInstR, _, _ := pGetModuleHandleW.Call(0)
	hInst = syscall.Handle(hInstR)
	bgR, _, _ := pGetSysColorBrush.Call(colorBtnFace)
	bgBrush = syscall.Handle(bgR)
}

// centeredPos returns the centered window position, clamped for tiny screens.
func centeredPos() (int32, int32) {
	sw, _, _ := pGetSystemMetrics.Call(smCxScreen)
	sh, _, _ := pGetSystemMetrics.Call(smCyScreen)
	x := (int32(sw) - winWidth) / 2
	y := (int32(sh) - winHeight) / 2
	if x < 0 {
		x = 40
	}
	if y < 0 {
		y = 40
	}
	return x, y
}

func createMainWindow() syscall.Handle {
	curR, _, _ := pLoadCursorW.Call(0, idcArrow)
	wc := wndClassExW{
		CbSize:        uint32(unsafe.Sizeof(wndClassExW{})),
		LpfnWndProc:   syscall.NewCallback(wndProc),
		HInstance:     hInst,
		HCursor:       syscall.Handle(curR),
		HbrBackground: bgBrush,
		LpszClassName: winClassName,
	}
	pRegisterClassExW.Call(uintptr(unsafe.Pointer(&wc)))

	posX, posY := centeredPos()
	hwndR, _, _ := pCreateWindowExW.Call(
		wsExControlPar,
		uintptr(unsafe.Pointer(winClassName)),
		uintptr(unsafe.Pointer(u16(txt.title))),
		wsOverlapped|wsCaption|wsSysMenu|wsMinimizeBox|wsVisible,
		uintptr(posX), uintptr(posY), winWidth, winHeight,
		0, 0, uintptr(hInst), 0,
	)
	hwnd := syscall.Handle(hwndR)
	if hwnd == 0 {
		return 0
	}
	pShowWindow.Call(uintptr(hwnd), swShow)
	pUpdateWindow.Call(uintptr(hwnd))
	return hwnd
}

func runMessageLoop(hwnd syscall.Handle) {
	if hwnd == 0 {
		return
	}
	var m msg
	for {
		r, _, _ := pGetMessageW.Call(uintptr(unsafe.Pointer(&m)), 0, 0, 0)
		if int32(r) <= 0 {
			return
		}
		dlg, _, _ := pIsDialogMessageW.Call(uintptr(hwnd), uintptr(unsafe.Pointer(&m)))
		if dlg == 0 {
			pTranslateMessage.Call(uintptr(unsafe.Pointer(&m)))
			pDispatchMessageW.Call(uintptr(unsafe.Pointer(&m)))
		}
	}
}

func main() {
	runtime.LockOSThread()
	enableDPIAwareness()
	txt = detectStrings()
	cfg = loadConfig()
	applyCLIOverrides(os.Args[1:])
	initInstance()
	runMessageLoop(createMainWindow())
}
