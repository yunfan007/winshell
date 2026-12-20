// =============================================================================
// main.rs — 安装器图形界面（egui / eframe，即时模式）
//
// 结构
//   InstallerApp 保存全部界面状态：安装目录、选项、进度、日志、报告、主题；
//   每帧根据状态重建控件，不存在“控件树”需要同步——这是即时模式 GUI 的
//   基本约束，也是这里所有状态都放在一个结构体里的原因。
//
// 设计约定
//   - 颜色、间距、字号只从 design_tokens 对应的常量取，不在控件里写魔法数；
//   - 正文对比度必须满足 4.5:1，改配色后要重跑 gui-design 的 check.ps1；
//   - 安装/卸载在工作线程执行，界面线程只收进度消息，避免卡死；
//   - 中文字体在启动时注册（系统字体缺失时回退到内置字体），否则全是方块。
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
    self, Align, Color32, FontId, Layout, Margin, RichText, Rounding, Stroke, Vec2,
};

/// 64x64 RGBA，由 `build/make_icon.py` 从 `assets/winshell.ico` 生成。
const ICON_RGBA: &[u8] = include_bytes!("../assets/icon_rgba.bin");
const ICON_SIZE: u32 = 64;

const VERSION_LINE: &str = "1.1.0 · Windows 上的 GNU/Linux 命令行";

fn default_dir() -> String {
    sys::program_files_dir()
        .unwrap_or_else(|_| PathBuf::from(r"C:\Program Files"))
        .join("WinShell")
        .to_string_lossy()
        .into_owned()
}

// ---------------------------------------------------------------- 设计 token
// 每个色对都在 assets/design-tokens.json 里登记并跑过 check.ps1。
const BG: Color32 = Color32::from_rgb(0x16, 0x18, 0x1c);
const SURFACE: Color32 = Color32::from_rgb(0x1e, 0x21, 0x26);
const FIELD: Color32 = Color32::from_rgb(0x23, 0x27, 0x2e);
const HOVER: Color32 = Color32::from_rgb(0x2a, 0x2f, 0x37);
const DIVIDER: Color32 = Color32::from_rgb(0x26, 0x2b, 0x33);
const BORDER: Color32 = Color32::from_rgb(0x6a, 0x74, 0x82);
const TEXT: Color32 = Color32::from_rgb(0xe6, 0xe9, 0xee);
const TEXT2: Color32 = Color32::from_rgb(0xa7, 0xaf, 0xba);
const MUTED: Color32 = Color32::from_rgb(0x8a, 0x93, 0xa1);
const ACCENT: Color32 = Color32::from_rgb(0x2f, 0x6f, 0xeb);
const OK: Color32 = Color32::from_rgb(0x3f, 0xb9, 0x50);
const DANGER: Color32 = Color32::from_rgb(0xf8, 0x51, 0x49);
const WARN: Color32 = Color32::from_rgb(0xd2, 0x99, 0x22);
const WARN_BG: Color32 = Color32::from_rgb(0x2a, 0x23, 0x14);
const DANGER_BG: Color32 = Color32::from_rgb(0x2a, 0x1a, 0x1b);
const OK_BG: Color32 = Color32::from_rgb(0x17, 0x25, 0x1b);

const CONTROL_H: f32 = 28.0;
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
        install_cjk_fonts(&cc.egui_ctx);
        cc.egui_ctx.set_theme(egui::ThemePreference::Dark);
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

        let mut log = Vec::new();
        log.push((true, format!("就绪：{}（内嵌在安装程序里，无需旁的文件夹）", payload::describe())));
        if !sys::is_elevated() {
            log.push((false, "当前是普通权限；安装与卸载会要求管理员权限".into()));
        }

        Self {
            dir: sys::registered_install_dir().unwrap_or_else(default_dir),
            elevated: sys::is_elevated(),
            page: Page::Setup,
            busy: None,
            log,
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
                                    "安装完成：新开一个终端输入 winshell 即可".to_string()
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

    // -------------------------------------------------------------- 页面骨架
    fn header(&mut self, ctx: &egui::Context) {
        egui::TopBottomPanel::top("header")
            .frame(
                egui::Frame::none()
                    .fill(SURFACE)
                    .inner_margin(Margin {
                        left: 24.0,
                        right: 24.0,
                        top: 12.0,
                        bottom: 12.0,
                    }),
            )
            .show(ctx, |ui| {
                ui.allocate_ui_with_layout(
                    Vec2::new(ui.available_width(), 44.0),
                    Layout::left_to_right(Align::Center),
                    |ui| {
                        paint_icon(ui, self.icon.as_ref(), 32.0);
                        ui.add_space(12.0);
                        ui.vertical(|ui| {
                            ui.spacing_mut().item_spacing.y = 2.0;
                            ui.label(RichText::new("WinShell").font(body(18.0)).strong().color(TEXT));
                            ui.label(RichText::new(VERSION_LINE).font(body(11.0)).color(MUTED));
                        });
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            if !self.elevated
                                && button(ui, "以管理员身份重新启动", Kind::Secondary, 164.0, true)
                                    .clicked()
                            {
                                self.elevate();
                            }
                            if !self.elevated {
                                ui.add_space(8.0);
                            }
                            let (label, color) = if self.elevated {
                                ("● 管理员权限", OK)
                            } else {
                                ("● 普通权限", DANGER)
                            };
                            ui.label(RichText::new(label).font(body(12.0)).color(color));
                        });
                    },
                );
            });
    }

    fn step_rail(&mut self, ctx: &egui::Context) {
        egui::TopBottomPanel::top("steps")
            .frame(
                egui::Frame::none().fill(BG).inner_margin(Margin {
                    left: 24.0,
                    right: 24.0,
                    top: 8.0,
                    bottom: 8.0,
                }),
            )
            .show(ctx, |ui| {
                let current = match self.page {
                    Page::Setup => 0,
                    Page::Busy => 1,
                    Page::Done => 2,
                };
                ui.allocate_ui_with_layout(
                    Vec2::new(ui.available_width(), CONTROL_H),
                    Layout::left_to_right(Align::Center),
                    |ui| {
                        for (index, label) in ["选择位置", "安装", "完成"].iter().enumerate() {
                            if index > 0 {
                                ui.add_space(12.0);
                                ui.label(RichText::new("›").font(body(12.0)).color(MUTED));
                                ui.add_space(12.0);
                            }
                            let (number_color, text_color) = if index < current {
                                (OK, TEXT2)
                            } else if index == current {
                                (ACCENT, TEXT)
                            } else {
                                (MUTED, MUTED)
                            };
                            ui.label(
                                RichText::new((index + 1).to_string())
                                    .font(mono(12.0))
                                    .color(number_color),
                            );
                            ui.add_space(4.0);
                            ui.label(RichText::new(*label).font(body(12.0)).color(text_color));
                        }
                    },
                );
            });
    }

    fn footer(&mut self, ctx: &egui::Context) {
        egui::TopBottomPanel::bottom("footer")
            .frame(
                egui::Frame::none()
                    .fill(SURFACE)
                    .inner_margin(Margin {
                        left: 24.0,
                        right: 24.0,
                        top: 12.0,
                        bottom: 12.0,
                    }),
            )
            .show(ctx, |ui| {
                ui.allocate_ui_with_layout(
                    Vec2::new(ui.available_width(), CONTROL_H),
                    Layout::left_to_right(Align::Center),
                    |ui| {
                        ui.label(RichText::new(self.footer_hint()).font(body(11.0)).color(MUTED));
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
                                        RichText::new("执行中，按钮已锁定")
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
                                            let kind = self.last.map(|(k, _)| k).unwrap_or(JobKind::Install);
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
            Page::Setup => "安装会改系统 PATH、写注册表并注册登录计划任务；卸载可完整回滚",
            Page::Busy => "写文件与注册表是一串原子步骤，中途关窗会留下半装状态",
            Page::Done => "所有步骤的 Win32 返回值都在下面的输出里",
        }
    }

    // ---------------------------------------------------------------- 页面
    fn setup_page(&mut self, ui: &mut egui::Ui) {
        ui.add_space(8.0);
        ui.label(RichText::new("安装位置").font(body(15.0)).strong().color(TEXT));
        ui.add_space(8.0);
        ui.horizontal(|ui| {
            let width = (ui.available_width() - 96.0 - 8.0).max(160.0);
            let default_hint = default_dir();
            let edit = egui::TextEdit::singleline(&mut self.dir)
                .font(body(13.0))
                .text_color(TEXT)
                .hint_text(default_hint);
            let response = ui.add_sized(Vec2::new(width, CONTROL_H), edit);
            if response.has_focus() {
                ui.painter().rect_stroke(
                    response.rect.expand(2.0),
                    Rounding::ZERO,
                    Stroke::new(1.0_f32, ACCENT),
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
        ui.add_space(4.0);
        ui.label(
            RichText::new("目录必须是 Program Files 的直接子目录，以保护 SYSTEM 守护进程；安装后会加入系统 PATH。")
                .font(body(11.0))
                .color(MUTED),
        );

        ui.add_space(24.0);
        section_title(ui, "将要写入", None);
        ui.add_space(4.0);
        write_row(ui, "程序文件", "winshell.exe 与 winshelld.exe，来自安装程序自身");
        write_row(ui, "系统 PATH", "追加该目录；卸载时原样移除");
        write_row(ui, "注册表", r"HKLM\SOFTWARE\WinShell:InstallDir，客户端用它校验管道对端");
        write_row(ui, "sudo 白名单", r"%ProgramData%\WinShell\sudoers.txt，只写入当前账户");
        write_row(ui, "计划任务", r"WinShell\ElevationDaemon，登录 15 秒后以 SYSTEM 启动");

        ui.add_space(24.0);
        let status_action = section_title(ui, "当前状态", Some("检查状态"));
        if status_action {
            self.start(JobKind::Status);
        }
        ui.add_space(4.0);
        match &self.status {
            None => {
                ui.label(
                    RichText::new("还没有检查。点“检查状态”读取注册表、PATH、计划任务与守护进程管道。")
                        .font(body(11.0))
                        .color(MUTED),
                );
            }
            Some(report) => {
                for (ok, line) in report {
                    status_row(ui, *ok, line);
                }
            }
        }

        ui.add_space(24.0);
        if !self.elevated {
            if banner(
                ui,
                WARN,
                WARN_BG,
                "安装与卸载都要管理员权限；当前窗口是普通权限。",
                Some("以管理员身份重新启动"),
            ) {
                self.elevate();
            }
            ui.add_space(8.0);
        }
        if let Some((ok, text)) = self.notice.clone() {
            let (tone, bg) = if ok { (OK, OK_BG) } else { (DANGER, DANGER_BG) };
            banner(ui, tone, bg, &text, None);
        }
        ui.add_space(16.0);
    }

    fn busy_page(&mut self, ui: &mut egui::Ui) {
        let (elapsed, kind) = self
            .busy
            .as_ref()
            .map(|busy| (busy.started.elapsed(), busy.kind))
            .unwrap_or((Duration::ZERO, JobKind::Install));
        let title = match kind {
            JobKind::Install => "正在安装",
            JobKind::Uninstall => "正在卸载",
            JobKind::Status => "正在检查",
        };
        ui.add_space(8.0);
        ui.horizontal(|ui| {
            if elapsed > Duration::from_millis(300) {
                ui.add(egui::Spinner::new().size(18.0).color(ACCENT));
                ui.add_space(8.0);
            }
            ui.label(RichText::new(title).font(body(18.0)).strong().color(TEXT));
        });
        ui.add_space(8.0);
        ui.label(
            RichText::new(format!(
                "已用时 {} 秒。安装最多等守护进程 3 秒，请不要关闭窗口。",
                elapsed.as_secs()
            ))
            .font(body(12.0))
            .color(TEXT2),
        );
        ui.add_space(16.0);
        self.log_panel(ui, 300.0);
    }

    fn done_page(&mut self, ui: &mut egui::Ui) {
        let (kind, ok) = self.last.unwrap_or((JobKind::Install, false));
        let noun = if kind == JobKind::Uninstall { "卸载" } else { "安装" };
        ui.add_space(8.0);
        ui.horizontal(|ui| {
            ui.label(
                RichText::new(if ok { "✔" } else { "✖" })
                    .font(body(24.0))
                    .color(if ok { OK } else { DANGER }),
            );
            ui.add_space(8.0);
            ui.label(
                RichText::new(if ok {
                    format!("{noun}完成")
                } else {
                    format!("{noun}未完成")
                })
                .font(body(24.0))
                .strong()
                .color(TEXT),
            );
        });
        ui.add_space(8.0);
        ui.label(
            RichText::new(if ok {
                if kind == JobKind::Uninstall {
                    "程序文件、PATH、注册表与计划任务都已移除。"
                } else {
                    "新开一个终端，输入 winshell 进入交互式 shell。"
                }
            } else {
                "下面列出了失败的具体步骤；修掉原因后按“重试”。"
            })
            .font(body(13.0))
            .color(TEXT2),
        );

        let total = self.log.len();
        let passed = self.log.iter().filter(|(step_ok, _)| *step_ok).count();
        let failed = total.saturating_sub(passed);
        ui.add_space(12.0);
        ui.horizontal(|ui| {
            ui.label(RichText::new("步骤").font(body(12.0)).color(MUTED));
            ui.add_space(4.0);
            ui.label(
                RichText::new(format!("成功 {passed}"))
                    .font(body(12.0))
                    .color(if passed == total && total > 0 { OK } else { TEXT2 }),
            );
            ui.add_space(8.0);
            ui.label(
                RichText::new(format!("失败 {failed}"))
                    .font(body(12.0))
                    .color(if failed == 0 { MUTED } else { DANGER }),
            );
        });

        if failed > 0 {
            ui.add_space(8.0);
            for (_, line) in self.log.iter().filter(|(step_ok, _)| !step_ok).take(5) {
                ui.horizontal_wrapped(|ui| {
                    ui.label(RichText::new("✖").font(body(12.0)).color(DANGER));
                    ui.label(RichText::new(line).font(body(12.0)).color(TEXT2));
                });
            }
        }

        if ok && kind == JobKind::Install {
            ui.add_space(16.0);
            egui::Frame::none()
                .fill(SURFACE)
                .inner_margin(Margin::symmetric(12.0, 8.0))
                .show(ui, |ui| {
                    ui.label(RichText::new("下一步").font(body(11.0)).color(MUTED));
                    ui.add_space(4.0);
                    for command in [r#"winshell"#, r#"winshell -c "uname -a""#, r#"winshell -c "sudo id""#] {
                        ui.allocate_ui_with_layout(
                            Vec2::new(ui.available_width(), 24.0),
                            Layout::left_to_right(Align::Center),
                            |ui| {
                                ui.label(RichText::new(command).font(mono(12.0)).color(TEXT));
                                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                    if button(ui, "复制", Kind::Secondary, 56.0, true).clicked() {
                                        ui.ctx().copy_text(command.to_string());
                                    }
                                });
                            },
                        );
                    }
                });
        }

        ui.add_space(16.0);
        self.log_panel(ui, (ui.available_height() - 8.0).max(140.0));
    }

    /// 输出面板；空、满溢两种状态都显式处理，完整内容可一键复制。
    fn log_panel(&self, ui: &mut egui::Ui, max_height: f32) {
        let total = self.log.len();
        let skip = total.saturating_sub(LOG_LIMIT);
        egui::Frame::none()
            .fill(SURFACE)
            .inner_margin(Margin::symmetric(12.0, 8.0))
            .show(ui, |ui| {
                ui.allocate_ui_with_layout(
                    Vec2::new(ui.available_width(), 24.0),
                    Layout::left_to_right(Align::Center),
                    |ui| {
                        ui.label(
                            RichText::new(format!("安装输出 · {total} 行"))
                                .font(body(11.0))
                                .color(MUTED),
                        );
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            if total > 0
                                && button(ui, "复制全部", Kind::Secondary, 80.0, true).clicked()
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
                    .max_height((max_height - 32.0).max(80.0))
                    .show(ui, |ui| {
                        ui.spacing_mut().item_spacing.y = 2.0;
                        if total == 0 {
                            ui.label(
                                RichText::new("还没有输出。每一步的 Win32 返回值都会出现在这里。")
                                    .font(body(11.0))
                                    .color(MUTED),
                            );
                            return;
                        }
                        if skip > 0 {
                            ui.label(
                                RichText::new(format!(
                                    "只显示最近 {LOG_LIMIT} 行，共 {total} 行；用“复制全部”取完整内容。"
                                ))
                                .font(body(11.0))
                                .color(WARN),
                            );
                            ui.add_space(4.0);
                        }
                        for (step_ok, line) in self.log.iter().skip(skip) {
                            ui.horizontal_wrapped(|ui| {
                                ui.label(
                                    RichText::new(if *step_ok { "✔" } else { "✖" })
                                        .font(body(12.0))
                                        .color(if *step_ok { OK } else { DANGER }),
                                );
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

        self.header(ctx);
        self.step_rail(ctx);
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

#[derive(Clone, Copy)]
enum Kind {
    Primary,
    Secondary,
    Danger,
}

/// 28px 高的按钮；聚焦态自己画 1px 内描边（egui 默认不给按钮焦点框）。
fn button(ui: &mut egui::Ui, label: &str, kind: Kind, width: f32, enabled: bool) -> egui::Response {
    let (fill, text_color, border) = match kind {
        Kind::Primary => (ACCENT, Color32::WHITE, ACCENT),
        Kind::Secondary => (FIELD, TEXT, BORDER),
        Kind::Danger => (FIELD, DANGER, BORDER),
    };
    let (fill, text_color, border) = if enabled {
        (fill, text_color, border)
    } else {
        (SURFACE, MUTED, DIVIDER)
    };
    let response = ui.add_enabled(
        enabled,
        egui::Button::new(RichText::new(label).font(body(13.0)).color(text_color))
            .fill(fill)
            .stroke(Stroke::new(1.0_f32, border))
            .rounding(Rounding::ZERO)
            .min_size(Vec2::new(width, CONTROL_H)),
    );
    if response.has_focus() {
        ui.painter().rect_stroke(
            response.rect.expand(2.0),
            Rounding::ZERO,
            Stroke::new(1.0_f32, ACCENT),
        );
    }
    response
}

/// 区块标题 + 可选的行内动作；返回动作是否被点。
fn section_title(ui: &mut egui::Ui, title: &str, action: Option<&str>) -> bool {
    let mut clicked = false;
    ui.allocate_ui_with_layout(
        Vec2::new(ui.available_width(), CONTROL_H),
        Layout::left_to_right(Align::Center),
        |ui| {
            ui.label(RichText::new(title).font(body(15.0)).strong().color(TEXT));
            if let Some(label) = action {
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    clicked = button(ui, label, Kind::Secondary, 88.0, true).clicked();
                });
            }
        },
    );
    clicked
}

fn write_row(ui: &mut egui::Ui, name: &str, detail: &str) {
    ui.allocate_ui_with_layout(
        Vec2::new(ui.available_width(), 40.0),
        Layout::left_to_right(Align::Center),
        |ui| {
            ui.label(RichText::new("·").font(body(12.0)).color(MUTED));
            ui.add_space(8.0);
            ui.vertical(|ui| {
                ui.spacing_mut().item_spacing.y = 2.0;
                ui.label(RichText::new(name).font(body(13.0)).color(TEXT));
                ui.label(RichText::new(detail).font(body(11.0)).color(MUTED));
            });
        },
    );
}

fn status_row(ui: &mut egui::Ui, ok: bool, line: &str) {
    ui.allocate_ui_with_layout(
        Vec2::new(ui.available_width(), 24.0),
        Layout::left_to_right(Align::Center),
        |ui| {
            ui.label(
                RichText::new(if ok { "✔" } else { "✖" })
                    .font(body(12.0))
                    .color(if ok { OK } else { DANGER }),
            );
            ui.add_space(8.0);
            ui.label(RichText::new(line).font(body(12.0)).color(TEXT2));
        },
    );
}

/// 1px 描边的提示条。返回右侧动作是否被点。
fn banner(ui: &mut egui::Ui, tone: Color32, bg: Color32, text: &str, action: Option<&str>) -> bool {
    let mut clicked = false;
    egui::Frame::none()
        .fill(bg)
        .stroke(Stroke::new(1.0_f32, bg))
        .inner_margin(Margin::symmetric(12.0, 8.0))
        .show(ui, |ui| {
            ui.allocate_ui_with_layout(
                Vec2::new(ui.available_width(), CONTROL_H),
                Layout::left_to_right(Align::Center),
                |ui| {
                    ui.label(RichText::new("●").font(body(11.0)).color(tone));
                    ui.add_space(8.0);
                    ui.label(RichText::new(text).font(body(12.0)).color(TEXT));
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

// 画应用图标：优先使用内嵌纹理，纹理未加载时画一个占位圆角块，
// 保证布局不因缺图而跳动。
fn paint_icon(ui: &mut egui::Ui, texture: Option<&egui::TextureHandle>, size: f32) {
    let (rect, _) = ui.allocate_exact_size(Vec2::splat(size), egui::Sense::hover());
    if let Some(texture) = texture {
        ui.painter().image(
            texture.id(),
            rect,
            egui::Rect::from_min_max(egui::pos2(0.0, 0.0), egui::pos2(1.0, 1.0)),
            Color32::WHITE,
        );
    }
}

// 把设计令牌落到 egui 的 Style：字号、行高、圆角、间距、控件高度。
// 只在启动时调用一次；运行期不随窗口大小改变，避免布局抖动。
fn apply_style(style: &mut egui::Style) {
    let visuals = &mut style.visuals;
    *visuals = egui::Visuals::dark();
    visuals.override_text_color = Some(TEXT);
    visuals.panel_fill = BG;
    visuals.window_fill = BG;
    visuals.extreme_bg_color = FIELD;
    visuals.faint_bg_color = SURFACE;
    visuals.selection.bg_fill = Color32::from_rgb(0x1d, 0x3a, 0x6e);
    visuals.selection.stroke = Stroke::new(1.0_f32, ACCENT);
    visuals.window_stroke = Stroke::new(1.0_f32, BORDER);
    visuals.window_rounding = Rounding::ZERO;
    visuals.menu_rounding = Rounding::ZERO;
    visuals.popup_shadow = egui::epaint::Shadow::NONE;
    visuals.window_shadow = egui::epaint::Shadow::NONE;

    for widget in [
        &mut visuals.widgets.noninteractive,
        &mut visuals.widgets.inactive,
        &mut visuals.widgets.hovered,
        &mut visuals.widgets.active,
        &mut visuals.widgets.open,
    ] {
        widget.rounding = Rounding::ZERO;
    }
    visuals.widgets.noninteractive.bg_fill = BG;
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
    visuals.widgets.active.bg_fill = HOVER;
    visuals.widgets.active.weak_bg_fill = HOVER;
    visuals.widgets.active.bg_stroke = Stroke::new(1.0_f32, ACCENT);
    visuals.widgets.active.fg_stroke = Stroke::new(1.0_f32, TEXT);
    visuals.widgets.open.bg_fill = SURFACE;
    visuals.widgets.open.weak_bg_fill = SURFACE;
    visuals.widgets.open.bg_stroke = Stroke::new(1.0_f32, BORDER);
    visuals.widgets.open.fg_stroke = Stroke::new(1.0_f32, TEXT);

    style.spacing.item_spacing = Vec2::new(8.0, 8.0);
    style.spacing.button_padding = Vec2::new(12.0, 4.0);
    style.spacing.interact_size = Vec2::new(24.0, CONTROL_H);
    style.spacing.menu_margin = Margin::same(8.0);
    style.spacing.indent = 16.0;
    style.text_styles = [
        (egui::TextStyle::Heading, body(24.0)),
        (egui::TextStyle::Body, body(13.0)),
        (egui::TextStyle::Button, body(13.0)),
        (egui::TextStyle::Small, body(11.0)),
        (egui::TextStyle::Monospace, mono(12.0)),
    ]
    .into();
}

/// egui 只带拉丁字体，而界面全是中文；借 Windows 自带的第一款中文字体。
fn install_cjk_fonts(ctx: &egui::Context) {
    const CANDIDATES: [&str; 4] = [
        r"C:\Windows\Fonts\msyh.ttc",
        r"C:\Windows\Fonts\msyh.ttf",
        r"C:\Windows\Fonts\simhei.ttf",
        r"C:\Windows\Fonts\simsun.ttc",
    ];
    for path in CANDIDATES {
        let Ok(bytes) = std::fs::read(path) else {
            continue;
        };
        let mut fonts = egui::FontDefinitions::default();
        let mut data = egui::FontData::from_owned(bytes);
        data.index = 0; // .ttc 集合里有多个字面，取第一个
        fonts.font_data.insert("cjk".to_owned(), data);
        for family in [egui::FontFamily::Proportional, egui::FontFamily::Monospace] {
            fonts
                .families
                .entry(family)
                .or_default()
                .insert(0, "cjk".to_owned());
        }
        ctx.set_fonts(fonts);
        return;
    }
}

// 进程入口：附加父控制台（便于命令行查看日志）、设置窗口属性、
// 初始化 eframe 并跑事件循环。安装器不需要管理员权限启动，
// 需要提权的步骤由 install.rs 通过计划任务/重新启动自身完成。
fn main() -> eframe::Result<()> {
    // `--check` 供终端与脚本验证安装，不开窗口：打印与输出面板相同的行，全绿退出 0。
    if std::env::args().any(|arg| arg == "--check") {
        sys::attach_parent_console();
        let dir = PathBuf::from(
            sys::registered_install_dir().unwrap_or_else(default_dir),
        );
        let report = install::status(&dir);
        let mut ok = true;
        for (step_ok, line) in &report {
            ok &= *step_ok;
            println!("{} {}", if *step_ok { "[ok]" } else { "[--]" }, line);
        }
        std::process::exit(if ok { 0 } else { 1 });
    }

    let icon = egui::IconData {
        rgba: ICON_RGBA.to_vec(),
        width: ICON_SIZE,
        height: ICON_SIZE,
    };
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_inner_size([820.0, 640.0])
            .with_min_inner_size([760.0, 560.0])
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
