//! The look shared with the SEDS ground station and FlightForge: the dark theme
//! and tokens of the station's design_system.css and FlightForge's theme.rs.
//! Keep the values equal to theirs. The thermocouple board's UI has the same file.
use eframe::egui::{self, Color32, CornerRadius, FontId, Response, RichText, Stroke, TextStyle, Ui, vec2};

pub const PAGE: u32 = 0x030712;
pub const SURFACE: u32 = 0x0b1628;
pub const SURFACE_2: u32 = 0x142033;
pub const BAR: u32 = 0x08111d;
pub const LINE: u32 = 0x314156;
pub const TEXT: u32 = 0xedf3ff;
pub const MUTED: u32 = 0x9fb0c7;
pub const BUTTON: u32 = 0x162235;
pub const BUTTON_LINE: u32 = 0x5a6d89;
pub const ACCENT: u32 = 0x7cc6ff;
pub const ON_ACCENT: u32 = 0x04121f;
pub const CURVE: u32 = 0x4c8dff;
/// Analog channels: the first colours of the station's `series_color`.
pub const CHANNELS: [u32; 4] = [0xf97316, 0x22d3ee, 0xa3e635, 0xf43f5e];
/// The selected page in the navigation rail.
const NAV: [u32; 3] = [0x16354a, 0x284c61, 0xb8e4f3];

pub const GAP: f32 = 8.0;
pub const GROUP_GAP: f32 = 12.0;
pub const PADDING: f32 = 16.0;
pub const RADIUS: u8 = 10;
pub const CARD_RADIUS: u8 = 14;
pub const BUTTON_MIN_HEIGHT: f32 = 44.0;
pub const TEXT_XS: f32 = 12.0;
pub const TEXT_SM: f32 = 13.0;
pub const TEXT_MD: f32 = 15.0;
pub const TEXT_LG: f32 = 18.0;
pub const TEXT_XL: f32 = 22.0;

pub fn colour(value: u32) -> Color32 {
    let [_, r, g, b] = value.to_be_bytes();
    Color32::from_rgb(r, g, b)
}

fn line(value: u32) -> Stroke {
    Stroke::new(1.0_f32, colour(value))
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Tone {
    Neutral,
    Ok,
    Info,
    Warn,
    Danger,
}

impl Tone {
    /// Background, border, text.
    fn colours(self) -> [u32; 3] {
        match self {
            Tone::Neutral => [SURFACE_2, LINE, TEXT],
            Tone::Ok => [SURFACE_2, 0x3d7c71, 0x6ee7b7],
            Tone::Info => [0x11233a, ACCENT, 0xd8eeff],
            Tone::Warn => [0x3a2a0f, 0xf4b860, 0xfde7b0],
            Tone::Danger => [0x3a1620, 0xf07c96, 0xffd1db],
        }
    }
    pub fn text(self) -> Color32 {
        colour(self.colours()[2])
    }
}

pub fn set_look(ctx: &egui::Context) {
    ctx.set_theme(egui::Theme::Dark);
    ctx.all_styles_mut(|style| {
        for (role, font) in [
            (TextStyle::Small, FontId::proportional(TEXT_XS)),
            (TextStyle::Body, FontId::proportional(TEXT_MD)),
            (TextStyle::Button, FontId::proportional(TEXT_MD)),
            (TextStyle::Heading, FontId::proportional(TEXT_XL)),
            (TextStyle::Monospace, FontId::monospace(TEXT_SM)),
        ] {
            style.text_styles.insert(role, font);
        }
        style.spacing.item_spacing = vec2(GAP, GAP);
        style.spacing.button_padding = vec2(PADDING, GAP);
        style.spacing.interact_size.y = BUTTON_MIN_HEIGHT;
        let v = &mut style.visuals;
        v.panel_fill = colour(PAGE);
        v.window_fill = colour(SURFACE);
        v.window_stroke = line(LINE);
        v.extreme_bg_color = colour(PAGE);
        v.weak_text_color = Some(colour(MUTED));
        v.error_fg_color = colour(0xf07c96);
        v.selection.bg_fill = colour(SURFACE_2);
        v.selection.stroke = line(ACCENT);
        let w = &mut v.widgets;
        for (widget, fill, border) in [
            (&mut w.noninteractive, SURFACE, LINE),
            (&mut w.inactive, BUTTON, BUTTON_LINE),
            (&mut w.hovered, SURFACE_2, ACCENT),
            (&mut w.active, SURFACE_2, ACCENT),
            (&mut w.open, SURFACE_2, ACCENT),
        ] {
            widget.corner_radius = RADIUS.into();
            widget.bg_fill = colour(fill);
            widget.weak_bg_fill = colour(fill);
            widget.bg_stroke = line(border);
            widget.fg_stroke = line(TEXT);
            widget.expansion = 0.0;
        }
    });
}

fn boxed(fill: u32, border: u32, radius: u8, margin: impl Into<egui::Margin>) -> egui::Frame {
    egui::Frame::new()
        .fill(colour(fill))
        .stroke(line(border))
        .corner_radius(CornerRadius::same(radius))
        .inner_margin(margin)
}

/// Full-width card (`.gs-card`).
pub fn card(ui: &mut Ui, add: impl FnOnce(&mut Ui)) {
    boxed(SURFACE, LINE, CARD_RADIUS, PADDING).show(ui, |ui| {
        ui.set_width(ui.available_width());
        add(ui);
    });
}

pub fn title(ui: &mut Ui, text: &str) {
    ui.label(RichText::new(text).size(TEXT_LG).strong());
}

pub fn muted(ui: &mut Ui, text: impl Into<String>) {
    ui.label(RichText::new(text).size(TEXT_SM).color(colour(MUTED)));
}

/// Small capitals above a group (`.gs-section-label`).
pub fn section_label(ui: &mut Ui, text: &str) {
    ui.label(RichText::new(text.to_uppercase()).size(11.0).extra_letter_spacing(1.0).color(colour(MUTED)));
}

/// Pill (`.gs-badge`).
pub fn badge(ui: &mut Ui, tone: Tone, text: &str) -> Response {
    let [fill, border, ink] = tone.colours();
    let ink = colour(if tone == Tone::Neutral { MUTED } else { ink });
    let t = RichText::new(text.to_uppercase()).size(11.0).extra_letter_spacing(0.4).color(ink);
    let galley = egui::WidgetText::from(t).into_galley(ui, Some(egui::TextWrapMode::Extend), f32::INFINITY, TextStyle::Small);
    let (rect, response) = ui.allocate_exact_size(vec2(galley.size().x + 18.0, 22.0), egui::Sense::hover());
    response.widget_info(|| egui::WidgetInfo::labeled(egui::WidgetType::Label, true, text));
    ui.painter().rect(rect, 11, colour(fill), line(border), egui::StrokeKind::Inside);
    ui.painter().galley(rect.center() - galley.size() / 2.0, galley, ink);
    response
}

/// One short line of status (`.gs-notice`).
pub fn note(ui: &mut Ui, tone: Tone, text: &str) {
    let [fill, border, ink] = tone.colours();
    boxed(fill, border, RADIUS, egui::Margin::symmetric(12, 8)).show(ui, |ui| {
        ui.set_width(ui.available_width());
        ui.label(RichText::new(text).size(TEXT_SM).color(colour(ink)));
    });
}

/// A notice with a dismiss button; true when that is pressed.
pub fn notice(ui: &mut Ui, tone: Tone, text: &str) -> bool {
    let [fill, border, ink] = tone.colours();
    boxed(fill, border, RADIUS, egui::Margin::symmetric(12, 8))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.spacing_mut().interact_size.y = 28.0;
            ui.spacing_mut().button_padding = vec2(10.0, 4.0);
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                let pressed = ui.button("Dismiss").clicked();
                ui.with_layout(egui::Layout::left_to_right(egui::Align::Center), |ui| {
                    ui.add(egui::Label::new(RichText::new(text).size(TEXT_SM).color(colour(ink))).wrap());
                });
                pressed
            })
            .inner
        })
        .inner
}

fn filled(ui: &mut Ui, enabled: bool, text: &str, [fill, border, ink]: [u32; 3]) -> Response {
    let text = RichText::new(text).color(colour(ink));
    ui.add_enabled(enabled, egui::Button::new(text).fill(colour(fill)).stroke(line(border)))
}

pub fn primary(ui: &mut Ui, enabled: bool, text: &str) -> Response {
    filled(ui, enabled, text, [ACCENT, ACCENT, ON_ACCENT])
}

pub fn danger(ui: &mut Ui, enabled: bool, text: &str) -> Response {
    filled(ui, enabled, text, Tone::Danger.colours())
}

/// One choice of a group; the chosen one has the accent border.
pub fn chip<T: PartialEq>(ui: &mut Ui, current: &mut T, this: T, text: &str) {
    let on = *current == this;
    let response = if on {
        filled(ui, true, text, [0x11233a, ACCENT, ACCENT])
    } else {
        filled(ui, true, text, [SURFACE, LINE, TEXT])
    };
    if response.clicked() {
        *current = this;
    }
}

/// A choice that is on or off by itself, in its own colour while on.
pub fn toggle(ui: &mut Ui, on: &mut bool, text: &str, ink: u32) -> Response {
    let look = if *on { [0x11233a, ink, ink] } else { [SURFACE, LINE, MUTED] };
    let response = filled(ui, true, text, look);
    if response.clicked() {
        *on = !*on;
    }
    response
}

/// A square check box; the widgets' usual corners would make it look like a radio button.
pub fn check(ui: &mut Ui, enabled: bool, on: &mut bool, text: &str) -> Response {
    ui.scope(|ui| {
        ui.spacing_mut().interact_size.y = 28.0;
        ui.spacing_mut().icon_width = 18.0;
        ui.spacing_mut().icon_width_inner = 11.0;
        let w = &mut ui.visuals_mut().widgets;
        for widget in [&mut w.noninteractive, &mut w.inactive, &mut w.hovered, &mut w.active] {
            widget.corner_radius = 4.into();
        }
        w.inactive.fg_stroke = Stroke::new(2.0_f32, colour(ACCENT));
        ui.add_enabled(enabled, egui::Checkbox::new(on, RichText::new(text).color(colour(TEXT))))
    })
    .inner
}

/// A round light, drawn as an outline while off.
pub fn lamp(ui: &mut Ui, on: bool, ink: Color32, name: &str, sense: egui::Sense) -> Response {
    let size = ui.spacing().interact_size.y.min(28.0);
    let (rect, response) = ui.allocate_exact_size(vec2(size, size), sense);
    response.widget_info(|| egui::WidgetInfo::selected(egui::WidgetType::Checkbox, true, on, name));
    let p = ui.painter();
    let fill = if on { ink } else { colour(SURFACE_2) };
    let edge = if on { ink } else { ink.gamma_multiply(0.5) };
    p.circle(rect.center(), 9.0, fill, Stroke::new(1.5_f32, edge));
    if response.has_focus() || (sense.senses_click() && response.hovered()) {
        p.circle_stroke(rect.center(), 12.0, line(ACCENT));
    }
    response.on_hover_text(name)
}

/// One-line text input as tall as a button.
pub fn text_field(ui: &mut Ui, enabled: bool, text: &mut String, width: f32, hint: &str) -> Response {
    let edit = egui::TextEdit::singleline(text)
        .desired_width(width.min(ui.available_width() - 2.0 * GAP))
        .hint_text(hint)
        .margin(egui::Margin::symmetric(GAP as i8, 0))
        .min_size(vec2(0.0, BUTTON_MIN_HEIGHT))
        .vertical_align(egui::Align::Center);
    ui.add_enabled(enabled, edit)
}

/// A page in the navigation rail.
pub fn nav_item(ui: &mut Ui, on: bool, text: &str, icon: impl FnOnce(&egui::Painter, egui::Rect, Stroke)) -> Response {
    let (rect, response) = ui.allocate_exact_size(vec2(ui.available_width(), BUTTON_MIN_HEIGHT), egui::Sense::click());
    response.widget_info(|| egui::WidgetInfo::selected(egui::WidgetType::Button, true, on, text));
    let p = ui.painter();
    let ink = if on { colour(NAV[2]) } else { colour(0xcbd5e1) };
    if on {
        p.rect(rect, 9, colour(NAV[0]), line(NAV[1]), egui::StrokeKind::Inside);
    } else if response.hovered() {
        p.rect_filled(rect, 9, colour(SURFACE_2));
    }
    if response.has_focus() {
        p.rect_stroke(rect, 9, Stroke::new(2.0_f32, colour(ACCENT)), egui::StrokeKind::Inside);
    }
    let left = rect.left_center() + vec2(10.0, 0.0);
    icon(p, egui::Rect::from_min_size(left - vec2(0.0, 10.0), vec2(20.0, 20.0)), Stroke::new(1.5_f32, ink));
    p.text(left + vec2(30.0, 0.0), egui::Align2::LEFT_CENTER, text, FontId::proportional(14.0), ink);
    response
}

/// Equal metric tiles: label, value, and a small line below; they wrap in whole rows.
pub fn tiles(ui: &mut Ui, all: &[(&str, String, String)]) {
    tiles_coloured(ui, all, &[]);
}

/// As [`tiles`], with a label colour for each; the accent where none is given.
pub fn tiles_coloured(ui: &mut Ui, all: &[(&str, String, String)], inks: &[u32]) {
    let fits = ((ui.available_width() + GAP) / (170.0 + GAP)) as usize;
    let columns = fits.clamp(1, all.len().max(1));
    for (r, row) in all.chunks(columns).enumerate() {
        ui.columns(columns, |cols| {
            for (c, (ui, (label, value, small))) in cols.iter_mut().zip(row).enumerate() {
                let ink = inks.get(r * columns + c).copied().unwrap_or(ACCENT);
                boxed(SURFACE, LINE, RADIUS, GROUP_GAP).show(ui, |ui| {
                    ui.set_width(ui.available_width());
                    ui.spacing_mut().item_spacing.y = 4.0;
                    let one_line = |ui: &mut Ui, t: RichText| ui.add(egui::Label::new(t).truncate());
                    one_line(ui, RichText::new(*label).size(TEXT_SM).color(colour(ink)));
                    one_line(ui, RichText::new(value).size(TEXT_XL).strong());
                    one_line(ui, RichText::new(small).size(TEXT_XS).color(colour(MUTED)));
                });
            }
        });
    }
}

/// Label beside the control, or above it in a narrow window (`.gs-form-row`).
pub fn form_row(ui: &mut Ui, label: &str, help: &str, add: impl FnOnce(&mut Ui)) {
    let text = |ui: &mut Ui| {
        let r = ui.label(RichText::new(label).size(TEXT_SM).color(colour(MUTED)));
        if !help.is_empty() {
            r.on_hover_text(help);
        }
    };
    if ui.available_width() < 480.0 {
        text(ui);
        add(ui);
        return;
    }
    ui.horizontal(|ui| {
        ui.allocate_ui_with_layout(
            vec2(200.0, ui.spacing().interact_size.y.min(28.0)),
            egui::Layout::left_to_right(egui::Align::Center),
            |ui| {
                ui.set_min_width(200.0);
                text(ui);
            },
        );
        add(ui);
        if !help.is_empty() {
            ui.add(egui::Label::new(RichText::new(help).size(TEXT_XS).color(colour(MUTED))).truncate());
        }
    });
}

/// Selectable fixed-width text.
pub fn code(ui: &mut Ui, text: &str) {
    ui.add(egui::Label::new(RichText::new(text).monospace()).wrap());
}
