/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/// The site a rule is for: a host name such as `example.com` or `localhost`, or an IP address such as `127.0.0.1` or
/// `[::1]`. A host name also stands for the hosts below it, so a rule for `example.com` is one for
/// `mail.example.com` too.
///
/// It is kept as a URL parser serializes a host, in lower case and without a trailing dot. Whoever makes one from what
/// a user typed parses that as a URL first; this type only refuses text that cannot be such a host, so that a damaged
/// file cannot produce a rule that matches by accident.
#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub struct SitePattern(String);

impl SitePattern {
    /// The pattern named by the text, or `None` if the text is not a serialized host.
    pub fn parse(text: &str) -> Option<Self> {
        if text.is_empty() || text.len() > 255 {
            return None;
        }

        if let Some(address) = text.strip_prefix('[') {
            let address = address.strip_suffix(']')?;
            let is_ipv6 = !address.is_empty()
                && address
                    .bytes()
                    .all(|byte| matches!(byte, b'0'..=b'9' | b'a'..=b'f' | b':' | b'.'));
            return is_ipv6.then(|| Self(text.to_owned()));
        }

        let is_label_byte = |byte: u8| matches!(byte, b'a'..=b'z' | b'0'..=b'9' | b'-' | b'_');
        let is_host_name = text
            .split('.')
            .all(|label| !label.is_empty() && label.bytes().all(is_label_byte));
        is_host_name.then(|| Self(text.to_owned()))
    }

    pub fn as_str(&self) -> &str {
        &self.0
    }

    /// Whether this is an IP address, which stands for itself only.
    fn is_ip_address(&self) -> bool {
        self.0.starts_with('[') || is_ipv4_address(&self.0)
    }

    /// Whether a rule for this pattern is one for the host: the host is the pattern, or is below it.
    ///
    /// The host is as a URL parser serializes it. A fully qualified name, with a trailing dot, is the same host.
    pub fn covers(&self, host: &str) -> bool {
        let host = host.strip_suffix('.').unwrap_or(host);
        if host == self.0 {
            return true;
        }
        if self.is_ip_address() || is_ipv4_address(host) || host.starts_with('[') {
            return false;
        }
        host.strip_suffix(self.as_str()).is_some_and(|rest| rest.ends_with('.'))
    }

    /// How closely the pattern names a host it covers: of two that cover a host, the longer wins.
    pub fn specificity(&self) -> usize {
        self.0.len()
    }
}

fn is_ipv4_address(host: &str) -> bool {
    let mut parts = 0;
    for part in host.split('.') {
        if part.is_empty() || part.len() > 3 || !part.bytes().all(|byte| byte.is_ascii_digit()) {
            return false;
        }
        parts += 1;
    }
    parts == 4
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pattern(text: &str) -> SitePattern {
        SitePattern::parse(text).unwrap_or_else(|| panic!("{text:?} should be a pattern"))
    }

    #[test]
    fn parses_serialized_hosts() {
        for text in [
            "example.com",
            "localhost",
            "a-b.example",
            "xn--bcher-kva.example",
            "127.0.0.1",
            "[::1]",
            "[2001:db8::1]",
            "under_score.example",
        ] {
            assert_eq!(pattern(text).as_str(), text);
        }
    }

    #[test]
    fn refuses_text_that_is_not_a_serialized_host() {
        for text in [
            "",
            "Example.com",
            "example.com.",
            ".example.com",
            "example..com",
            "example.com:8080",
            "https://example.com",
            "example.com/path",
            "user@example.com",
            "*.example.com",
            "exa mple.com",
            "bücher.example",
            "[::1",
            "::1]",
            "[]",
            "[::G]",
        ] {
            assert_eq!(SitePattern::parse(text), None, "{text:?} should not be a pattern");
        }
        assert_eq!(SitePattern::parse(&"a".repeat(256)), None);
    }

    #[test]
    fn a_host_name_covers_itself_and_the_hosts_below_it() {
        let example = pattern("example.com");
        assert!(example.covers("example.com"));
        assert!(example.covers("www.example.com"));
        assert!(example.covers("a.b.example.com"));
        assert!(example.covers("example.com."));
        assert!(example.covers("www.example.com."));

        assert!(!example.covers("com"));
        assert!(!example.covers("badexample.com"));
        assert!(!example.covers("example.com.evil.test"));
        assert!(!example.covers("example.org"));
        assert!(!example.covers(""));
    }

    #[test]
    fn a_pattern_below_a_host_does_not_cover_it() {
        let mail = pattern("mail.example.com");
        assert!(mail.covers("mail.example.com"));
        assert!(mail.covers("inbox.mail.example.com"));
        assert!(!mail.covers("example.com"));
        assert!(!mail.covers("www.example.com"));
    }

    #[test]
    fn an_ip_address_covers_itself_only() {
        let v4 = pattern("127.0.0.1");
        assert!(v4.covers("127.0.0.1"));
        assert!(!v4.covers("1.127.0.0.1"));
        assert!(!v4.covers("127.0.0.2"));

        let v6 = pattern("[::1]");
        assert!(v6.covers("[::1]"));
        assert!(!v6.covers("[::2]"));
        assert!(!v6.covers("::1"));

        // NB: "0.1" is a host name here, and the address "127.0.0.1" is not below it.
        assert!(!pattern("0.1").covers("127.0.0.1"));
    }

    #[test]
    fn the_longer_pattern_is_the_more_specific() {
        assert!(pattern("mail.example.com").specificity() > pattern("example.com").specificity());
    }
}
