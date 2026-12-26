// =============================================================================
// main.rs — 安装器图形界面（egui / eframe，即时模式）
//
// 界面结构（按 gui-design 规范重做）：
//   左侧固定 212px 导航栏：应用标识、三步流程（选择位置 / 安装 / 完成）、
//   权限状态；右侧白色内容区 + 底部按钮栏。
//
// 设计纪律
//   - 颜色、间距、字号全部来自本文件的 const token，并与
//     assets/design-tokens.json 一致；改动配色后重跑 gui-design/check.ps1；
//   - 浅色主题，正文 14px、次要 13px、辅助 12px；间距只用 4/8/12/16/24/32；
//   - 即时模式：直角或 4px 圆角、无投影、无悬浮卡片；按钮 32px 高；
//   - 图标用 painter 画单色矢量图形，不用 emoji；
//   - 安装/卸载在工作线程执行，界面线程只收进度消息，避免卡死；
//   - 字体：Segoe UI（拉丁）+ 微软雅黑（中文回退链），启动时注册。
//
// 与安装逻辑的分工：本文件只负责“问”和“显示”，真正的文件写入、
// 服务注册、注册表操作都在 install.rs / sys.rs，失败原因原样呈现给用户。
// =============================================================================

#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod install;
mod payload;
mod sys;

use std::path::PathBuf;
use std::sync::mpsc::{self, Receiver};
use std::time::{Duration, Instant};

use eframe::egui::{
    self, Align, Align2, Color32, FontId, Layout, Margin, RichText, Rounding, Stroke, Vec2,
};

/// 64x64 RGBA，由 `scripts/make_icon.py` 从 `assets/winshell.ico` 生成。
const ICON_RGBA: &[u8] = include_bytes!("../assets/icon_rgba.bin");
const ICON_SIZE: u32 = 64;

const VERSION: &str = env!("CARGO_PKG_VERSION");

fn default_dir() -> String {
    sys::program_files_dir()
        .unwrap_or_else(|_| PathBuf::from(r"C:\Program Files"))
        .join("WinShell")
        .to_string_lossy()
        .into_owned()
}

// ---------------------------------------------------------------- 设计 token
// 每个色对都在 assets/design-tokens.json 里登记并跑过 check.ps1。
const BG: Color32 = Color32::from_rgb(0xFF, 0xFF, 0xFF);
const SURFACE: Color32 = Color32::from_rgb(0xF4, 0xF5, 0xF7);
const FIELD: Color32 = Color32::from_rgb(0xFF, 0xFF, 0xFF);
const HOVER: Color32 = Color32::from_rgb(0xE9, 0xEC, 0xEF);
const PRESSED: Color32 = Color32::from_rgb(0xDD, 0xE1, 0xE6);
const DIVIDER: Color32 = Color32::from_rgb(0xDD, 0xE1, 0xE6);
const BORDER: Color32 = Color32::from_rgb(0x7A, 0x82, 0x8E);
const TEXT: Color32 = Color32::from_rgb(0x1B, 0x1F, 0x24);
const TEXT2: Color32 = Color32::from_rgb(0x4A, 0x52, 0x60);
const MUTED: Color32 = Color32::from_rgb(0x5E, 0x67, 0x75);
const ACCENT: Color32 = Color32::from_rgb(0x0B, 0x5F, 0xD0);
const ACCENT_HOVER: Color32 = Color32::from_rgb(0x0A, 0x52, 0xB5);
const ACCENT_SOFT: Color32 = Color32::from_rgb(0xE8, 0xF0, 0xFC);
const OK: Color32 = Color32::from_rgb(0x16, 0x7A, 0x48);
const OK_BG: Color32 = Color32::from_rgb(0xE6, 0xF4, 0xEC);
const DANGER: Color32 = Color32::from_rgb(0xB4, 0x23, 0x18);
const DANGER_BG: Color32 = Color32::from_rgb(0xFD, 0xEC, 0xEA);
const WARN: Color32 = Color32::from_rgb(0x8A, 0x52, 0x00);
const WARN_BG: Color32 = Color32::from_rgb(0xFD, 0xF3, 0xE2);
const WHITE: Color32 = Color32::from_rgb(0xFF, 0xFF, 0xFF);

const RADIUS: f32 = 4.0;
const CONTROL_H: f32 = 32.0;
const LOG_LIMIT: usize = 400;

fn body(size: f32) -> FontId {
    FontId::proportional(size)
}

fn mono(size: f32) -> FontId {
    FontId::monospace(size)
}

#[derive(Clone, Copy, PartialEq, Eq, Default)]
enum Page {
    #[default]
    Setup,
    Busy,
    Done,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum JobKind {
    Install,
    Uninstall,
    Status,
}

struct Busy {
    rx: Receiver<Vec<(bool, String)>>,
    started: Instant,
    kind: JobKind,
}

struct InstallerApp {
    dir: String,
    elevated: bool,
    page: Page,
    busy: Option<Busy>,
    log: Vec<(bool, String)>,
    status: Option<Vec<(bool, String)>>,
    last: Option<(JobKind, bool)>,
    notice: Option<(bool, String)>,
    confirm_uninstall: bool,
    icon: Option<egui::TextureHandle>,
}

impl InstallerApp {
    fn new(cc: &eframe::CreationContext<'_>) -> Self {
        install_fonts(&cc.egui_ctx);
        cc.egui_ctx.set_theme(egui::ThemePreference::Light);
        cc.egui_ctx.all_styles_mut(apply_style);

        let icon = {
            let image = egui::ColorImage::from_rgba_unmultiplied(
                [ICON_SIZE as usize, ICON_SIZE as usize],
                ICON_RGBA,
            );
            Some(cc.egui_ctx.load_texture(
                "winshell-icon",
                image,
                egui::TextureOptions::LINEAR,
            ))
        };

        Self {
            dir: sys::registered_install_dir().unwrap_or_else(default_dir),
            elevated: sys::is_elevated(),
            page: Page::Setup,
            busy: None,
            log: Vec::new(),
            status: None,
            last: None,
            notice: None,
            confirm_uninstall: false,
            icon,
        }
    }

    fn install_path(&self) -> PathBuf {
        PathBuf::from(self.dir.trim().trim_matches('"'))
    }

    fn can_install(&self) -> bool {
        self.elevated && !self.dir.trim().is_empty() && self.busy.is_none()
    }

    fn start(&mut self, kind: JobKind) {
        let dir = self.install_path();
        let (tx, rx) = mpsc::channel();
        std::thread::spawn(move || {
            let report = match kind {
                JobKind::Install => install::install(&dir),
                JobKind::Uninstall => install::uninstall(&dir),
                JobKind::Status => install::status(&dir),
            };
            let _ = tx.send(report);
        });
        self.busy = Some(Busy {
            rx,
            started: Instant::now(),
            kind,
        });
        self.page = Page::Busy;
        self.notice = None;
        self.confirm_uninstall = false;
        self.log.clear();
    }

    fn poll(&mut self, ctx: &egui::Context) {
        let Some(busy) = self.busy.as_ref() else {
            return;
        };
        match busy.rx.try_recv() {
            Ok(report) => {
                let kind = busy.kind;
                let ok = report.iter().all(|(step_ok, _)| *step_ok);
                self.busy = None;
                self.log = report;
                match kind {
                    JobKind::Status => {
                        self.status = Some(self.log.clone());
                        self.page = Page::Setup;
                    }
                    JobKind::Install | JobKind::Uninstall => {
                        self.last = Some((kind, ok));
                        self.page = Page::Done;
                        self.notice = Some((
                            ok,
                            match (kind, ok) {
                                (JobKind::Install, true) => {
                                    "安装完成：在终端输入 winshell，或按 Win+R 输入 WinShell 打开".to_string()
                                }
                                (JobKind::Install, false) => "安装没有全部成功，原因见下面的步骤".to_string(),
                                (_, true) => "卸载完成".to_string(),
                                (_, false) => "卸载没有全部成功，原因见下面的步骤".to_string(),
                            },
                        ));
                    }
                }
            }
            Err(mpsc::TryRecvError::Empty) => ctx.request_repaint_after(Duration::from_millis(100)),
            Err(mpsc::TryRecvError::Disconnected) => {
                self.busy = None;
                self.page = Page::Setup;
                self.notice = Some((false, "工作线程异常退出，没有返回任何结果".into()));
            }
        }
    }

    fn elevate(&mut self) {
        match sys::relaunch_elevated() {
            Ok(()) => std::process::exit(0),
            Err(message) => self.notice = Some((false, message)),
        }
    }

    fn uninstalling_step(&self) -> bool {
        match self.busy.as_ref().map(|b| b.kind) {
            Some(JobKind::Uninstall) => true,
            Some(_) => false,
            None => matches!(self.last, Some((JobKind::Uninstall, _))),
        }
    }

    // -------------------------------------------------------------- 页面骨架
    fn sidebar(&mut self, ctx: &egui::Context) {
        let frame = egui::Frame::none()
            .fill(SURFACE)
            .inner_margin(Margin {
                left: 16.0,
                right: 16.0,
                top: 16.0,
                bottom: 16.0,
            });
        egui::SidePanel::left("sidebar")
            .exact_width(212.0)
            .resizable(false)
            .frame(frame)
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    paint_icon(ui, self.icon.as_ref(), 36.0);
                    ui.add_space(8.0);
                    ui.vertical(|ui| {
                        ui.spacing_mut().item_spacing.y = 0.0;
                        ui.label(RichText::new("WinShell").font(body(20.0)).color(TEXT));
                        ui.label(
                            RichText::new(format!("安装程序 · {VERSION}"))
                                .font(body(12.0))
                                .color(MUTED),
                        );
                    });
                });

                ui.add_space(24.0);
                ui.label(RichText::new("安装流程").font(body(12.0)).color(MUTED));
                ui.add_space(8.0);
                let current = match self.page {
                    Page::Setup => 0,
                    Page::Busy => 1,
                    Page::Done => 2,
                };
                let action_label = if self.uninstalling_step() { "卸载" } else { "安装" };
                let labels = ["选择位置", action_label, "完成"];
                ui.spacing_mut().item_spacing.y = 4.0;
                for (index, label) in labels.iter().enumerate() {
                    let state = if index < current {
                        StepState::Done
                    } else if index == current {
                        StepState::Active
                    } else {
                        StepState::Pending
                    };
                    step_row(ui, index + 1, label, state);
                }

                let remaining = ui.available_height();
                if remaining > 76.0 {
                    ui.add_space(remaining - 76.0);
                }
                ui.spacing_mut().item_spacing.y = 4.0;
                egui::Frame::none()
                    .fill(BG)
                    .stroke(Stroke::new(1.0_f32, DIVIDER))
                    .rounding(Rounding::same(RADIUS))
                    .inner_margin(Margin::symmetric(12.0, 8.0))
                    .show(ui, |ui| {
                        ui.horizontal(|ui| {
                            paint_shield(ui, if self.elevated { OK } else { DANGER });
                            ui.add_space(4.0);
                            ui.label(
                                RichText::new(if self.elevated { "管理员权限" } else { "普通权限" })
                                    .font(body(13.0))
                                    .color(if self.elevated { OK } else { DANGER }),
                            );
                        });
                        if !self.elevated {
                            ui.add_space(4.0);
                            if button(ui, "以管理员身份重新启动", Kind::Secondary, 156.0, true)
                                .clicked()
                            {
                                self.elevate();
                            }
                        }
                    });
            });
    }

    fn footer(&mut self, ctx: &egui::Context) {
        let frame = egui::Frame::none()
            .fill(SURFACE)
            .inner_margin(Margin {
                left: 24.0,
                right: 24.0,
                top: 12.0,
                bottom: 12.0,
            });
        egui::TopBottomPanel::bottom("footer")
            .frame(frame)
            .show(ctx, |ui| {
                ui.allocate_ui_with_layout(
                    Vec2::new(ui.available_width(), CONTROL_H),
                    Layout::left_to_right(Align::Center),
                    |ui| {
                        ui.label(RichText::new(self.footer_hint()).font(body(12.0)).color(MUTED));
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            match self.page {
                                Page::Setup => {
                                    if button(ui, "安装", Kind::Primary, 96.0, self.can_install())
                                        .clicked()
                                    {
                                        self.start(JobKind::Install);
                                    }
                                    let (label, kind) = if self.confirm_uninstall {
                                        ("确认卸载", Kind::Danger)
                                    } else {
                                        ("卸载", Kind::Secondary)
                                    };
                                    if button(ui, label, kind, 96.0, self.elevated).clicked() {
                                        if self.confirm_uninstall {
                                            self.start(JobKind::Uninstall);
                                        } else {
                                            self.confirm_uninstall = true;
                                        }
                                    }
                                    if button(ui, "退出", Kind::Secondary, 72.0, true).clicked() {
                                        ctx.send_viewport_cmd(egui::ViewportCommand::Close);
                                    }
                                }
                                Page::Busy => {
                                    ui.label(
                                        RichText::new("正在执行，按钮已锁定")
                                            .font(body(12.0))
                                            .color(MUTED),
                                    );
                                }
                                Page::Done => {
                                    let retry = matches!(self.last, Some((_, false)));
                                    if button(
                                        ui,
                                        if retry { "重试" } else { "完成" },
                                        Kind::Primary,
                                        96.0,
                                        true,
                                    )
                                    .clicked()
                                    {
                                        if retry {
                                            let kind =
                                                self.last.map(|(k, _)| k).unwrap_or(JobKind::Install);
                                            self.start(kind);
                                        } else {
                                            ctx.send_viewport_cmd(egui::ViewportCommand::Close);
                                        }
                                    }
                                    if retry
                                        && button(ui, "关闭", Kind::Secondary, 72.0, true).clicked()
                                    {
                                        ctx.send_viewport_cmd(egui::ViewportCommand::Close);
                                    }
                                }
                            }
                        });
                    },
                );
            });
    }

    fn footer_hint(&self) -> &'static str {
        match self.page {
            Page::Setup => "安装会写入 PATH、App Paths、计划任务与终端配置",
            Page::Busy => "正在执行系统操作，请不要关闭窗口",
            Page::Done => "每一步返回值都在“步骤输出”里，可一键复制",
        }
    }

    // ---------------------------------------------------------------- 页面
    fn setup_page(&mut self, ui: &mut egui::Ui) {
        page_heading(
            ui,
            "选择安装位置",
            "确认安装目录与将要写入的系统项，然后点击“安装”。",
        );

        section_label(ui, "安装位置");
        ui.add_space(8.0);
        ui.horizontal(|ui| {
            let width = (ui.available_width() - 88.0 - 8.0).max(200.0);
            let default_hint = default_dir();
            let edit = egui::TextEdit::singleline(&mut self.dir)
                .font(body(14.0))
                .text_color(TEXT)
                .hint_text(RichText::new(default_hint).color(MUTED));
            let response = ui.scope(|ui| {
                let v = &mut ui.visuals_mut().widgets;
                for w in [&mut v.inactive, &mut v.hovered, &mut v.active] {
                    w.bg_fill = FIELD;
                    w.weak_bg_fill = FIELD;
                    w.fg_stroke = Stroke::new(1.0_f32, TEXT);
                    w.bg_stroke = Stroke::new(1.0_f32, BORDER);
                }
                v.hovered.bg_stroke = Stroke::new(1.0_f32, ACCENT);
                v.active.bg_stroke = Stroke::new(1.0_f32, ACCENT);
                ui.add_sized(Vec2::new(width, CONTROL_H), edit)
            });
            let response = response.inner;
            if response.has_focus() {
                ui.painter().rect_stroke(
                    response.rect.expand(2.0),
                    Rounding::same(RADIUS + 2.0),
                    Stroke::new(2.0_f32, ACCENT),
                );
            }
            if response.changed() {
                self.confirm_uninstall = false;
            }
            if button(ui, "恢复默认", Kind::Secondary, 88.0, true).clicked() {
                self.dir = default_dir();
                self.confirm_uninstall = false;
            }
        });
        ui.add_space(8.0);
        ui.label(
            RichText::new("目录必须是 Program Files 的直接子目录。安装后任意管理员都能在 Win+R 中输入 WinShell 启动。")
                .font(body(12.0))
                .color(MUTED),
        );

        ui.add_space(24.0);
        section_label(ui, "将写入的系统项");
        ui.add_space(8.0);
        egui::Frame::none()
            .fill(SURFACE)
            .stroke(Stroke::new(1.0_f32, DIVIDER))
            .rounding(Rounding::same(RADIUS))
            .inner_margin(Margin::symmetric(12.0, 8.0))
            .show(ui, |ui| {
                ui.spacing_mut().item_spacing.y = 0.0;
                item_row(ui, "程序文件", &payload::describe());
                item_row(
                    ui,
                    "系统搜索",
                    "写入系统 PATH 与 App Paths，并登记到 Windows 应用列表",
                );
                item_row(
                    ui,
                    "访问权限",
                    "SYSTEM 与管理员完全控制，Users 读取执行；所有账户都能运行",
                );
                item_row(
                    ui,
                    "计划任务",
                    r"WinShell\ElevationDaemon，登录 15 秒后以 SYSTEM 启动",
                );
                item_row(
                    ui,
                    "终端集成",
                    "在 Windows Terminal 的配置文件列表中加入 WinShell",
                );
                item_row(
                    ui,
                    "卸载信息",
                    r"设置 → 应用可一键卸载；卸载器与 sudo 白名单保留在 ProgramData\WinShell",
                );
            });

        ui.add_space(16.0);
        let status_label = if self.status.is_some() { "重新检查" } else { "检查状态" };
        let status_action = section_with_action(ui, "当前状态", Some(status_label));
        if status_action {
            self.start(JobKind::Status);
        }
        ui.add_space(8.0);
        egui::Frame::none()
            .fill(SURFACE)
            .stroke(Stroke::new(1.0_f32, DIVIDER))
            .rounding(Rounding::same(RADIUS))
            .inner_margin(Margin::symmetric(12.0, 10.0))
            .show(ui, |ui| match &self.status {
                None => {
                    ui.label(
                        RichText::new("尚未检查。检查会读取注册表、PATH、App Paths、应用列表、计划任务与守护进程管道，不会修改系统。")
                            .font(body(13.0))
                            .color(TEXT2),
                    );
                }
                Some(report) if report.is_empty() => {
                    ui.label(RichText::new("没有返回任何状态项。").font(body(13.0)).color(TEXT2));
                }
                Some(report) => {
                    ui.spacing_mut().item_spacing.y = 4.0;
                    for (ok, line) in report {
                        status_row(ui, *ok, line);
                    }
                }
            });

        ui.add_space(16.0);
        if !self.elevated {
            if banner(
                ui,
                WARN,
                WARN_BG,
                "安装与卸载都需要管理员权限；当前窗口是普通权限。",
                Some("以管理员身份重新启动"),
            ) {
                self.elevate();
            }
            ui.add_space(8.0);
        }
        if let Some((ok, text)) = self.notice.clone() {
            let (tone, bg) = if ok { (OK, OK_BG) } else { (DANGER, DANGER_BG) };
            banner(ui, tone, bg, &text, None);
            ui.add_space(8.0);
        }
    }

    fn busy_page(&mut self, ui: &mut egui::Ui) {
        let (elapsed, kind) = self
            .busy
            .as_ref()
            .map(|busy| (busy.started.elapsed(), busy.kind))
            .unwrap_or((Duration::ZERO, JobKind::Install));
        let (title, subtitle) = match kind {
            JobKind::Install => ("正在安装", "正在写入程序文件、注册表与系统任务。"),
            JobKind::Uninstall => ("正在卸载", "正在删除程序文件、注册表与系统任务。"),
            JobKind::Status => ("正在检查", "正在读取注册表、PATH 与计划任务状态。"),
        };
        page_heading(ui, title, subtitle);
        ui.horizontal(|ui| {
            if elapsed > Duration::from_millis(300) {
                ui.add(egui::Spinner::new().size(16.0).color(ACCENT));
                ui.add_space(8.0);
            }
            ui.label(
                RichText::new(format!("已用时 {} 秒", elapsed.as_secs()))
                    .font(body(13.0))
                    .color(TEXT2),
            );
        });
        ui.add_space(16.0);
        self.log_panel(ui, (ui.available_height() - 8.0).max(160.0));
    }

    fn done_page(&mut self, ui: &mut egui::Ui) {
        let (kind, ok) = self.last.unwrap_or((JobKind::Install, false));
        let noun = if kind == JobKind::Uninstall { "卸载" } else { "安装" };
        let title = if ok {
            format!("{noun}完成")
        } else {
            format!("{noun}未完成")
        };
        let subtitle = match (kind, ok) {
            (JobKind::Uninstall, true) => "程序文件、PATH、App Paths、应用列表、计划任务与终端配置都已移除。",
            (JobKind::Uninstall, false) => "下面列出了失败的具体步骤；修掉原因后按“重试”。",
            (_, true) => "可以立即使用：在终端输入 winshell，或按 Win+R 输入 WinShell。",
            (_, false) => "下面列出了失败的具体步骤；修掉原因后按“重试”。",
        };
        ui.horizontal(|ui| {
            let (rect, _) = ui.allocate_exact_size(Vec2::splat(36.0), egui::Sense::hover());
            let center = rect.center();
            let color = if ok { OK } else { DANGER };
            ui.painter().circle_filled(center, 16.0, color);
            if ok {
                paint_check(ui.painter(), center, 9.0, WHITE);
            } else {
                paint_cross(ui.painter(), center, 9.0, WHITE);
            }
            ui.add_space(12.0);
            ui.vertical(|ui| {
                ui.spacing_mut().item_spacing.y = 2.0;
                ui.label(RichText::new(title).font(body(24.0)).color(TEXT));
                ui.label(RichText::new(subtitle).font(body(13.0)).color(TEXT2));
            });
        });

        let total = self.log.len();
        let passed = self.log.iter().filter(|(step_ok, _)| *step_ok).count();
        let failed = total.saturating_sub(passed);
        ui.add_space(12.0);
        ui.horizontal(|ui| {
            ui.label(RichText::new("步骤结果").font(body(13.0)).color(MUTED));
            ui.add_space(4.0);
            ui.label(
                RichText::new(format!("成功 {passed}"))
                    .font(body(13.0))
                    .color(if total > 0 && failed == 0 { OK } else { TEXT2 }),
            );
            ui.add_space(8.0);
            ui.label(
                RichText::new(format!("失败 {failed}"))
                    .font(body(13.0))
                    .color(if failed == 0 { MUTED } else { DANGER }),
            );
        });

        if failed > 0 {
            ui.add_space(8.0);
            egui::Frame::none()
                .fill(DANGER_BG)
                .stroke(Stroke::new(1.0_f32, DANGER))
                .rounding(Rounding::same(RADIUS))
                .inner_margin(Margin::symmetric(12.0, 8.0))
                .show(ui, |ui| {
                    ui.spacing_mut().item_spacing.y = 4.0;
                    for (_, line) in self.log.iter().filter(|(step_ok, _)| !step_ok) {
                        ui.horizontal_wrapped(|ui| {
                            paint_status_badge(ui, false, 14.0);
                            ui.add_space(4.0);
                            ui.label(RichText::new(line).font(body(13.0)).color(TEXT));
                        });
                    }
                });
        }

        if ok && kind == JobKind::Install {
            ui.add_space(16.0);
            section_label(ui, "接下来");
            ui.add_space(8.0);
            egui::Frame::none()
                .fill(SURFACE)
                .stroke(Stroke::new(1.0_f32, DIVIDER))
                .rounding(Rounding::same(RADIUS))
                .inner_margin(Margin::symmetric(12.0, 8.0))
                .show(ui, |ui| {
                    ui.spacing_mut().item_spacing.y = 4.0;
                    next_row(ui, "在终端里运行", "winshell", Some("winshell"));
                    next_row(
                        ui,
                        "运行对话框",
                        "按 Win + R，输入 WinShell 回车",
                        Some("WinShell"),
                    );
                    next_row(
                        ui,
                        "Windows Terminal",
                        "标签页下拉列表的配置文件里选择 WinShell",
                        None,
                    );
                });
        }

        ui.add_space(16.0);
        self.log_panel(ui, (ui.available_height() - 8.0).max(120.0));
    }

    /// 输出面板；空态、满溢都显式处理，完整内容可一键复制。
    fn log_panel(&self, ui: &mut egui::Ui, max_height: f32) {
        let total = self.log.len();
        let skip = total.saturating_sub(LOG_LIMIT);
        egui::Frame::none()
            .fill(SURFACE)
            .stroke(Stroke::new(1.0_f32, DIVIDER))
            .rounding(Rounding::same(RADIUS))
            .inner_margin(Margin::symmetric(12.0, 8.0))
            .show(ui, |ui| {
                ui.allocate_ui_with_layout(
                    Vec2::new(ui.available_width(), 28.0),
                    Layout::left_to_right(Align::Center),
                    |ui| {
                        ui.label(
                            RichText::new(format!("步骤输出 · {total} 行"))
                                .font(body(12.0))
                                .color(MUTED),
                        );
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            if total > 0
                                && button(ui, "复制全部", Kind::Secondary, 76.0, true).clicked()
                            {
                                let mut text = String::new();
                                for (step_ok, line) in &self.log {
                                    text.push_str(if *step_ok { "[ok] " } else { "[--] " });
                                    text.push_str(line);
                                    text.push('\n');
                                }
                                ui.ctx().copy_text(text);
                            }
                        });
                    },
                );
                ui.add_space(4.0);
                egui::ScrollArea::vertical()
                    .auto_shrink([false, false])
                    .stick_to_bottom(true)
                    .max_height((max_height - 48.0).max(60.0))
                    .show(ui, |ui| {
                        ui.spacing_mut().item_spacing = Vec2::new(6.0, 4.0);
                        if total == 0 {
                            ui.label(
                                RichText::new("还没有输出。执行完成后每一步的结果都会出现在这里。")
                                    .font(body(13.0))
                                    .color(TEXT2),
                            );
                            return;
                        }
                        if skip > 0 {
                            ui.label(
                                RichText::new(format!(
                                    "只显示最近 {LOG_LIMIT} 行，共 {total} 行；用“复制全部”取完整内容。"
                                ))
                                .font(body(12.0))
                                .color(WARN),
                            );
                            ui.add_space(4.0);
                        }
                        for (step_ok, line) in self.log.iter().skip(skip) {
                            ui.horizontal_wrapped(|ui| {
                                paint_status_badge(ui, *step_ok, 14.0);
                                ui.add_space(2.0);
                                ui.label(RichText::new(line).font(mono(12.0)).color(TEXT2));
                            });
                        }
                    });
            });
    }
}

impl eframe::App for InstallerApp {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        self.poll(ctx);

        if self.busy.is_some() && ctx.input(|i| i.viewport().close_requested()) {
            ctx.send_viewport_cmd(egui::ViewportCommand::CancelClose);
        }

        if !ctx.wants_keyboard_input() {
            let escape = ctx.input(|i| i.key_pressed(egui::Key::Escape));
            let enter = ctx.input(|i| i.key_pressed(egui::Key::Enter));
            // 焦点在某个控件上时，Enter 属于那个控件（egui 会自己激活它），
            // 这里再抢一次就会变成“点卸载却开始安装”。
            let focus_free = ctx.memory(|memory| memory.focused().is_none());
            if escape && self.busy.is_none() {
                ctx.send_viewport_cmd(egui::ViewportCommand::Close);
            }
            if enter && focus_free && self.page == Page::Setup && self.can_install() {
                self.start(JobKind::Install);
            }
        }

        self.sidebar(ctx);
        self.footer(ctx);

        egui::CentralPanel::default()
            .frame(
                egui::Frame::none()
                    .fill(BG)
                    .inner_margin(Margin::symmetric(24.0, 16.0)),
            )
            .show(ctx, |ui| {
                egui::ScrollArea::vertical()
                    .auto_shrink([false, false])
                    .show(ui, |ui| match self.page {
                        Page::Setup => self.setup_page(ui),
                        Page::Busy => self.busy_page(ui),
                        Page::Done => self.done_page(ui),
                    });
            });
    }
}

// ------------------------------------------------------------------ 组件

#[derive(Clone, Copy, PartialEq, Eq)]
enum Kind {
    Primary,
    Secondary,
    Danger,
}

/// 32px 高的按钮；各交互态（默认/悬停/按下/禁用）通过临时 WidgetVisuals
/// 交给 egui 自带的 Button 绘制，聚焦态额外画 2px 主色描边。
fn button(ui: &mut egui::Ui, label: &str, kind: Kind, width: f32, enabled: bool) -> egui::Response {
    let (fill, hover, press, text_color, border) = match kind {
        Kind::Primary => (ACCENT, ACCENT_HOVER, ACCENT_HOVER, WHITE, ACCENT),
        Kind::Secondary => (BG, HOVER, PRESSED, TEXT, BORDER),
        Kind::Danger => (BG, DANGER_BG, DANGER_BG, DANGER, BORDER),
    };
    let text_color = if enabled { text_color } else { MUTED };
    let active_border = if kind == Kind::Primary { press } else { ACCENT };
    let response = ui
        .scope(|ui| {
            let w = &mut ui.visuals_mut().widgets;
            w.inactive.bg_fill = fill;
            w.inactive.weak_bg_fill = fill;
            w.inactive.bg_stroke = Stroke::new(1.0_f32, border);
            w.inactive.fg_stroke = Stroke::new(1.0_f32, text_color);
            w.hovered.bg_fill = hover;
            w.hovered.weak_bg_fill = hover;
            w.hovered.bg_stroke = Stroke::new(1.0_f32, border);
            w.hovered.fg_stroke = Stroke::new(1.0_f32, text_color);
            w.active.bg_fill = press;
            w.active.weak_bg_fill = press;
            w.active.bg_stroke = Stroke::new(1.0_f32, active_border);
            w.active.fg_stroke = Stroke::new(1.0_f32, text_color);
            w.noninteractive.bg_fill = SURFACE;
            w.noninteractive.weak_bg_fill = SURFACE;
            w.noninteractive.bg_stroke = Stroke::new(1.0_f32, DIVIDER);
            w.noninteractive.fg_stroke = Stroke::new(1.0_f32, TEXT);
            ui.add_enabled(
                enabled,
                egui::Button::new(RichText::new(label).font(body(14.0)).color(text_color))
                    .rounding(Rounding::same(RADIUS))
                    .min_size(Vec2::new(width, CONTROL_H)),
            )
        })
        .inner;
    if response.has_focus() {
        ui.painter().rect_stroke(
            response.rect.expand(2.0),
            Rounding::same(RADIUS + 2.0),
            Stroke::new(2.0_f32, ACCENT),
        );
    }
    response
}

fn page_heading(ui: &mut egui::Ui, title: &str, subtitle: &str) {
    ui.add_space(4.0);
    ui.label(RichText::new(title).font(body(24.0)).color(TEXT));
    ui.add_space(4.0);
    ui.label(RichText::new(subtitle).font(body(13.0)).color(TEXT2));
    ui.add_space(16.0);
}

fn section_label(ui: &mut egui::Ui, title: &str) {
    ui.label(RichText::new(title).font(body(16.0)).color(TEXT));
}

/// 区块标题 + 可选的行内动作；返回动作是否被点。
fn section_with_action(ui: &mut egui::Ui, title: &str, action: Option<&str>) -> bool {
    let mut clicked = false;
    ui.allocate_ui_with_layout(
        Vec2::new(ui.available_width(), CONTROL_H),
        Layout::left_to_right(Align::Center),
        |ui| {
            ui.label(RichText::new(title).font(body(16.0)).color(TEXT));
            if let Some(label) = action {
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    clicked = button(ui, label, Kind::Secondary, 88.0, true).clicked();
                });
            }
        },
    );
    clicked
}

fn item_row(ui: &mut egui::Ui, name: &str, detail: &str) {
    ui.allocate_ui_with_layout(
        Vec2::new(ui.available_width(), 32.0),
        Layout::left_to_right(Align::Center),
        |ui| {
            ui.add_sized(
                Vec2::new(84.0, 20.0),
                egui::Label::new(RichText::new(name).font(body(14.0)).color(TEXT)),
            );
            ui.add_space(8.0);
            ui.label(RichText::new(detail).font(body(13.0)).color(TEXT2));
        },
    );
}

fn status_row(ui: &mut egui::Ui, ok: bool, line: &str) {
    ui.allocate_ui_with_layout(
        Vec2::new(ui.available_width(), 24.0),
        Layout::left_to_right(Align::Center),
        |ui| {
            paint_status_badge(ui, ok, 16.0);
            ui.add_space(8.0);
            ui.label(RichText::new(line).font(body(13.0)).color(TEXT2));
        },
    );
}

fn next_row(ui: &mut egui::Ui, label: &str, detail: &str, copy: Option<&str>) {
    ui.allocate_ui_with_layout(
        Vec2::new(ui.available_width(), 34.0),
        Layout::left_to_right(Align::Center),
        |ui| {
            ui.add_sized(
                Vec2::new(104.0, 20.0),
                egui::Label::new(RichText::new(label).font(body(13.0)).color(TEXT2)),
            );
            ui.add_space(8.0);
            ui.label(RichText::new(detail).font(mono(13.0)).color(TEXT));
            if let Some(value) = copy {
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    if button(ui, "复制", Kind::Secondary, 56.0, true).clicked() {
                        ui.ctx().copy_text(value.to_string());
                    }
                });
            }
        },
    );
}

/// 1px 描边的提示条。返回右侧动作是否被点。
fn banner(ui: &mut egui::Ui, tone: Color32, bg: Color32, text: &str, action: Option<&str>) -> bool {
    let mut clicked = false;
    egui::Frame::none()
        .fill(bg)
        .stroke(Stroke::new(1.0_f32, tone))
        .rounding(Rounding::same(RADIUS))
        .inner_margin(Margin::symmetric(12.0, 8.0))
        .show(ui, |ui| {
            ui.allocate_ui_with_layout(
                Vec2::new(ui.available_width(), CONTROL_H),
                Layout::left_to_right(Align::Center),
                |ui| {
                    let (rect, _) = ui.allocate_exact_size(Vec2::splat(14.0), egui::Sense::hover());
                    ui.painter().circle_filled(rect.center(), 5.0, tone);
                    ui.add_space(8.0);
                    ui.label(RichText::new(text).font(body(13.0)).color(TEXT));
                    if let Some(label) = action {
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            clicked = button(ui, label, Kind::Secondary, 164.0, true).clicked();
                        });
                    }
                },
            );
        });
    clicked
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum StepState {
    Active,
    Done,
    Pending,
}

fn step_row(ui: &mut egui::Ui, number: usize, label: &str, state: StepState) {
    let (rect, _) = ui.allocate_exact_size(
        Vec2::new(ui.available_width(), 36.0),
        egui::Sense::hover(),
    );
    let center = egui::pos2(rect.left() + 20.0, rect.center().y);
    if state == StepState::Active {
        ui.painter()
            .rect_filled(rect, Rounding::same(RADIUS), ACCENT_SOFT);
    }
    match state {
        StepState::Done => {
            ui.painter().circle_filled(center, 10.0, OK);
            paint_check(ui.painter(), center, 6.0, WHITE);
        }
        StepState::Active => {
            ui.painter().circle_filled(center, 10.0, ACCENT);
            ui.painter().text(
                center,
                Align2::CENTER_CENTER,
                number.to_string(),
                body(12.0),
                WHITE,
            );
        }
        StepState::Pending => {
            ui.painter()
                .circle_stroke(center, 9.0, Stroke::new(1.0_f32, BORDER));
            ui.painter().text(
                center,
                Align2::CENTER_CENTER,
                number.to_string(),
                body(12.0),
                MUTED,
            );
        }
    }
    let color = match state {
        StepState::Active => TEXT,
        StepState::Done => TEXT2,
        StepState::Pending => MUTED,
    };
    ui.painter().text(
        egui::pos2(rect.left() + 40.0, center.y),
        Align2::LEFT_CENTER,
        label,
        body(14.0),
        color,
    );
}

// -------------------------------------------------------------- 矢量图标

fn paint_check(painter: &egui::Painter, center: egui::Pos2, radius: f32, color: Color32) {
    let pts = vec![
        center + egui::vec2(-0.48 * radius, 0.02 * radius),
        center + egui::vec2(-0.12 * radius, 0.38 * radius),
        center + egui::vec2(0.50 * radius, -0.34 * radius),
    ];
    painter.add(egui::Shape::line(
        pts,
        Stroke::new((radius * 0.28).max(1.5), color),
    ));
}

fn paint_cross(painter: &egui::Painter, center: egui::Pos2, radius: f32, color: Color32) {
    let r = radius * 0.52;
    let stroke = Stroke::new((radius * 0.28).max(1.5), color);
    painter.line_segment(
        [center + egui::vec2(-r, -r), center + egui::vec2(r, r)],
        stroke,
    );
    painter.line_segment(
        [center + egui::vec2(r, -r), center + egui::vec2(-r, r)],
        stroke,
    );
}

/// 圆形状态徽标：绿色圆里白色对勾，或红色圆里白色叉。
fn paint_status_badge(ui: &mut egui::Ui, ok: bool, size: f32) {
    let (rect, _) = ui.allocate_exact_size(Vec2::splat(size), egui::Sense::hover());
    let center = rect.center();
    let radius = size * 0.5;
    let color = if ok { OK } else { DANGER };
    ui.painter().circle_filled(center, radius, color);
    if ok {
        paint_check(ui.painter(), center, radius * 0.82, WHITE);
    } else {
        paint_cross(ui.painter(), center, radius * 0.82, WHITE);
    }
}

/// 单色盾牌，用于侧栏的权限状态。
fn paint_shield(ui: &mut egui::Ui, color: Color32) {
    let (rect, _) = ui.allocate_exact_size(Vec2::new(14.0, 16.0), egui::Sense::hover());
    let c = rect.center();
    let pts = vec![
        c + egui::vec2(-5.5, -6.0),
        c + egui::vec2(5.5, -6.0),
        c + egui::vec2(5.5, 1.0),
        c + egui::vec2(0.0, 6.5),
        c + egui::vec2(-5.5, 1.0),
    ];
    ui.painter()
        .add(egui::Shape::convex_polygon(pts, color, Stroke::NONE));
}

// 画应用图标：优先使用内嵌纹理，缺图时画占位块，保证布局不跳动。
fn paint_icon(ui: &mut egui::Ui, texture: Option<&egui::TextureHandle>, size: f32) {
    let (rect, _) = ui.allocate_exact_size(Vec2::splat(size), egui::Sense::hover());
    if let Some(texture) = texture {
        ui.painter().image(
            texture.id(),
            rect,
            egui::Rect::from_min_max(egui::pos2(0.0, 0.0), egui::pos2(1.0, 1.0)),
            Color32::WHITE,
        );
    } else {
        ui.painter().rect_filled(rect, Rounding::same(RADIUS), SURFACE);
    }
}

// 把设计令牌落到 egui 的 Style：字号、间距、圆角、控件高度。
// 只在启动时调用一次；运行期不随窗口大小改变，避免布局抖动。
fn apply_style(style: &mut egui::Style) {
    let visuals = &mut style.visuals;
    *visuals = egui::Visuals::light();
    visuals.override_text_color = Some(TEXT);
    visuals.panel_fill = BG;
    visuals.window_fill = BG;
    visuals.extreme_bg_color = FIELD;
    visuals.faint_bg_color = SURFACE;
    visuals.selection.bg_fill = ACCENT_SOFT;
    visuals.selection.stroke = Stroke::new(1.0_f32, ACCENT);
    visuals.window_rounding = Rounding::same(RADIUS);
    visuals.menu_rounding = Rounding::same(RADIUS);
    visuals.popup_shadow = egui::epaint::Shadow::NONE;
    visuals.window_shadow = egui::epaint::Shadow::NONE;

    for widget in [
        &mut visuals.widgets.noninteractive,
        &mut visuals.widgets.inactive,
        &mut visuals.widgets.hovered,
        &mut visuals.widgets.active,
        &mut visuals.widgets.open,
    ] {
        widget.rounding = Rounding::same(RADIUS);
    }
    visuals.widgets.noninteractive.bg_fill = BG;
    visuals.widgets.noninteractive.weak_bg_fill = BG;
    visuals.widgets.noninteractive.bg_stroke = Stroke::new(1.0_f32, DIVIDER);
    visuals.widgets.noninteractive.fg_stroke = Stroke::new(1.0_f32, TEXT);
    visuals.widgets.inactive.bg_fill = FIELD;
    visuals.widgets.inactive.weak_bg_fill = FIELD;
    visuals.widgets.inactive.bg_stroke = Stroke::new(1.0_f32, BORDER);
    visuals.widgets.inactive.fg_stroke = Stroke::new(1.0_f32, TEXT);
    visuals.widgets.hovered.bg_fill = HOVER;
    visuals.widgets.hovered.weak_bg_fill = HOVER;
    visuals.widgets.hovered.bg_stroke = Stroke::new(1.0_f32, BORDER);
    visuals.widgets.hovered.fg_stroke = Stroke::new(1.0_f32, TEXT);
    visuals.widgets.active.bg_fill = PRESSED;
    visuals.widgets.active.weak_bg_fill = PRESSED;
    visuals.widgets.active.bg_stroke = Stroke::new(1.0_f32, ACCENT);
    visuals.widgets.active.fg_stroke = Stroke::new(1.0_f32, TEXT);
    visuals.widgets.open.bg_fill = ACCENT_SOFT;
    visuals.widgets.open.weak_bg_fill = ACCENT_SOFT;
    visuals.widgets.open.bg_stroke = Stroke::new(1.0_f32, ACCENT);
    visuals.widgets.open.fg_stroke = Stroke::new(1.0_f32, TEXT);

    style.spacing.item_spacing = Vec2::new(8.0, 8.0);
    style.spacing.button_padding = Vec2::new(12.0, 6.0);
    style.spacing.interact_size = Vec2::new(24.0, CONTROL_H);
    style.spacing.menu_margin = Margin::same(8.0);
    style.spacing.indent = 16.0;
    style.text_styles = [
        (egui::TextStyle::Heading, body(24.0)),
        (egui::TextStyle::Body, body(14.0)),
        (egui::TextStyle::Button, body(14.0)),
        (egui::TextStyle::Small, body(12.0)),
        (egui::TextStyle::Monospace, mono(12.0)),
    ]
    .into();
}

/// 字体：Segoe UI 负责拉丁字符，微软雅黑（或等线/黑体/宋体）作为中文回退，
/// 等宽用 Consolas + 中文字体。egui 自带字体没有汉字，之前把中文放在首位
/// 又只有 11–13px，中文显得又小又挤；这里让系统界面字体打头。
fn install_fonts(ctx: &egui::Context) {
    let mut fonts = egui::FontDefinitions::default();
    let proportional = egui::FontFamily::Proportional;
    let monospace = egui::FontFamily::Monospace;

    if let Ok(bytes) = std::fs::read(r"C:\Windows\Fonts\segoeui.ttf") {
        fonts
            .font_data
            .insert("ws-ui-latin".to_owned(), egui::FontData::from_owned(bytes));
        fonts
            .families
            .entry(proportional.clone())
            .or_default()
            .insert(0, "ws-ui-latin".to_owned());
    }
    if let Ok(bytes) = std::fs::read(r"C:\Windows\Fonts\consola.ttf") {
        fonts
            .font_data
            .insert("ws-ui-mono".to_owned(), egui::FontData::from_owned(bytes));
        fonts
            .families
            .entry(monospace.clone())
            .or_default()
            .insert(0, "ws-ui-mono".to_owned());
    }

    const CJK_CANDIDATES: [&str; 5] = [
        r"C:\Windows\Fonts\msyh.ttc",
        r"C:\Windows\Fonts\Deng.ttf",
        r"C:\Windows\Fonts\simhei.ttf",
        r"C:\Windows\Fonts\simsun.ttc",
        r"C:\Windows\Fonts\msjh.ttc",
    ];
    for path in CJK_CANDIDATES {
        let Ok(bytes) = std::fs::read(path) else {
            continue;
        };
        let mut data = egui::FontData::from_owned(bytes);
        data.index = 0; // .ttc 集合取第一个字面（微软雅黑常规）
        fonts.font_data.insert("ws-ui-cjk".to_owned(), data);
        for family in [proportional, monospace] {
            let chain = fonts.families.entry(family).or_default();
            let position = chain.len().min(1);
            chain.insert(position, "ws-ui-cjk".to_owned());
        }
        break;
    }
    ctx.set_fonts(fonts);
}

// ------------------------------------------------------------- 命令行入口

fn print_report(report: &[(bool, String)]) -> bool {
    let mut ok = true;
    for (step_ok, line) in report {
        ok &= *step_ok;
        println!("{} {}", if *step_ok { "[ok]" } else { "[--]" }, line);
    }
    ok
}

fn cli_dir(args: &[String], flag: &str) -> PathBuf {
    args.iter()
        .skip_while(|a| a.as_str() != flag)
        .nth(1)
        .filter(|a| !a.starts_with("--"))
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(sys::registered_install_dir().unwrap_or_else(default_dir)))
}

// 进程入口：`--check` 只读检查，`--install [目录]` / `--uninstall [目录]`
// 供脚本与修复场景使用，其余情况打开图形界面。安装器清单要求
// requireAdministrator，图形界面与命令行模式默认都以管理员身份启动。
fn main() -> eframe::Result<()> {
    let args: Vec<String> = std::env::args().skip(1).collect();

    if args.iter().any(|arg| arg == "--check") {
        sys::attach_parent_console();
        let dir = cli_dir(&args, "--check");
        let ok = print_report(&install::status(&dir));
        std::process::exit(if ok { 0 } else { 1 });
    }

    for flag in ["--install", "--uninstall"] {
        if args.iter().any(|arg| arg == flag) {
            sys::attach_parent_console();
            if !sys::is_elevated() {
                println!("[--] {flag} 需要管理员权限，请以管理员身份运行安装程序");
                std::process::exit(2);
            }
            let dir = cli_dir(&args, flag);
            let report = if flag == "--install" {
                install::install(&dir)
            } else {
                install::uninstall(&dir)
            };
            let ok = print_report(&report);
            std::process::exit(if ok { 0 } else { 1 });
        }
    }

    let icon = egui::IconData {
        rgba: ICON_RGBA.to_vec(),
        width: ICON_SIZE,
        height: ICON_SIZE,
    };
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_inner_size([920.0, 700.0])
            .with_min_inner_size([840.0, 620.0])
            .with_icon(std::sync::Arc::new(icon))
            .with_title("WinShell 安装程序"),
        ..Default::default()
    };
    eframe::run_native(
        "WinShell 安装程序",
        options,
        Box::new(|cc| Ok(Box::new(InstallerApp::new(cc)))),
    )
}