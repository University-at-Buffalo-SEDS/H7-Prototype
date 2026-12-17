//! Picks a colour for the LEDs.
use crate::theme::{LINE, colour};
use eframe::egui::{self, Color32, Response, Stroke, Ui, vec2};

/// Full brightness: hue and saturation, both 0 to 1.
pub fn wheel_colour(hue: f32, saturation: f32) -> Color32 {
    let part = |shift: f32| {
        let x = ((hue + shift).rem_euclid(1.0) * 6.0 - 3.0).abs() - 1.0;
        (255.0 * (1.0 - saturation * (1.0 - x.clamp(0.0, 1.0)))).round() as u8
    };
    Color32::from_rgb(part(0.0), part(2.0 / 3.0), part(1.0 / 3.0))
}

/// Colour wheel: the angle is the hue, the distance from the centre the saturation.
pub fn colour_wheel(ui: &mut Ui, enabled: bool, diameter: f32, hue: &mut f32, saturation: &mut f32) -> Response {
    use std::f32::consts::TAU;
    const PARTS: u32 = 72;
    let sense = if enabled { egui::Sense::click_and_drag() } else { egui::Sense::hover() };
    let (rect, mut response) = ui.allocate_exact_size(vec2(diameter, diameter), sense);
    let (centre, radius) = (rect.center(), diameter / 2.0 - 6.0);
    if enabled
        && (response.dragged() || response.clicked())
        && let Some(at) = response.interact_pointer_pos()
    {
        let d = at - centre;
        let new = ((-d.y).atan2(d.x).rem_euclid(TAU) / TAU, (d.length() / radius).min(1.0));
        if new != (*hue, *saturation) {
            (*hue, *saturation) = new;
            response.mark_changed();
        }
    }
    let name = "Colour";
    response.widget_info(|| egui::WidgetInfo::labeled(egui::WidgetType::ColorButton, enabled, name));
    let shade = |c: Color32| if enabled { c } else { c.gamma_multiply(0.3) };
    let at = |hue: f32, saturation: f32| centre + radius * saturation * vec2((hue * TAU).cos(), -(hue * TAU).sin());
    let mut mesh = egui::Mesh::default();
    mesh.colored_vertex(centre, shade(Color32::WHITE));
    for i in 0..=PARTS {
        let hue = i as f32 / PARTS as f32;
        mesh.colored_vertex(at(hue, 1.0), shade(wheel_colour(hue, 1.0)));
        if i > 0 {
            mesh.add_triangle(0, i, i + 1);
        }
    }
    let p = ui.painter();
    p.add(mesh);
    p.circle_stroke(centre, radius, Stroke::new(1.0_f32, colour(LINE)));
    if enabled {
        p.circle(at(*hue, *saturation), 6.0, wheel_colour(*hue, *saturation), Stroke::new(2.0_f32, Color32::BLACK));
    }
    response
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_wheel_has_the_usual_colours() {
        for (hue, rgb) in [(0.0, [255, 0, 0]), (1.0 / 3.0, [0, 255, 0]), (2.0 / 3.0, [0, 0, 255]), (1.0 / 6.0, [255, 255, 0]), (0.5, [0, 255, 255])] {
            assert_eq!(wheel_colour(hue, 1.0).to_array()[..3], rgb, "hue {hue}");
            assert_eq!(wheel_colour(hue, 0.0), Color32::WHITE);
        }
    }
}
