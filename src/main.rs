//! `tuimail.exe`: tuimail on its own. ix links the same `tuimail::run` as its `tuimail`
//! role (ATT-55).

fn main() {
    std::process::exit(tuimail::run(std::env::args_os().skip(1).collect()))
}
