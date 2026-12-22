fn main() {
    println!("cargo:rustc-link-arg={}", std::env::var("APP_O").expect("APP_O: app.c, compiled (build.sh)"));
}
