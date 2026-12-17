//! `h7-ui`: desktop GUI (default) and headless CLI for the H7 Prototype board.

mod cli;
mod colour_wheel;
mod gui;
mod theme;

use clap::Parser;

fn main() {
    let args = cli::Cli::parse();
    let result = match args.command {
        None => gui::run(args.gui.port, !args.gui.link.no_encrypt, args.gui.link.key_file).map(|_| 0),
        Some(cli::Cmd::Gui(g)) => gui::run(g.port, !g.link.no_encrypt, g.link.key_file).map(|_| 0),
        Some(cmd) => cli::run(cmd),
    };
    match result {
        Ok(code) => std::process::exit(code),
        Err(e) => {
            eprintln!("error: {e:#}");
            std::process::exit(1);
        }
    }
}
