//! Bannerlator's private Wayland protocols, generated for both sides.
//! banner_ahb_v1 (v3) and banner_desktop_v1 (v2) are the Classic protocols, unchanged;
//! banner_present_v1 is the Rust compositor <-> Rust adapter pair protocol.

#[cfg(feature = "server")]
pub mod server {
    macro_rules! proto_server {
        ($m:ident, $file:literal) => {
            pub mod $m {
                use wayland_server;
                use wayland_server::protocol::*;
                pub mod __interfaces {
                    use wayland_server::protocol::__interfaces::*;
                    wayland_scanner::generate_interfaces!($file);
                }
                use self::__interfaces::*;
                wayland_scanner::generate_server_code!($file);
            }
        };
    }
    proto_server!(banner_ahb, "protocols/banner-ahb-v1.xml");
    proto_server!(banner_desktop, "protocols/banner-desktop-v1.xml");
    proto_server!(banner_present, "protocols/banner-present-v1.xml");
}

#[cfg(feature = "client")]
pub mod client {
    macro_rules! proto_client {
        ($m:ident, $file:literal) => {
            pub mod $m {
                use wayland_client;
                use wayland_client::protocol::*;
                pub mod __interfaces {
                    use wayland_client::protocol::__interfaces::*;
                    wayland_scanner::generate_interfaces!($file);
                }
                use self::__interfaces::*;
                wayland_scanner::generate_client_code!($file);
            }
        };
    }
    proto_client!(banner_ahb, "protocols/banner-ahb-v1.xml");
    proto_client!(banner_present, "protocols/banner-present-v1.xml");
}
