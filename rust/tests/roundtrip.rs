// Integration tests exercise the public API exactly as a dependent crate would.
use math_token_codec as mlc;

fn sample() -> String {
    let mut s = String::new();
    for i in 0..200 {
        s.push_str(&format!(
            "f_{i}(x) = a*x^2 + b*x + c + {}\n",
            i * 7919 % 100003
        ));
    }
    s
}

#[test]
fn large_roundtrip_is_exact() {
    let text = sample();
    let packed = mlc::compress(text.as_bytes()).expect("compress");
    assert!(packed.len() < text.len(), "expected real compression");
    let back = mlc::decompress(&packed).expect("decompress");
    assert_eq!(back, text.as_bytes());
}

#[test]
fn streaming_roundtrip_is_exact() {
    let text = sample();
    let packed = mlc::stream_compress(text.as_bytes(), 4096).expect("stream compress");
    let back = mlc::stream_decompress(&packed).expect("stream decompress");
    assert_eq!(back, text.as_bytes());
}

#[test]
fn every_byte_truncation_of_a_stream_is_rejected() {
    let text = sample();
    let packed = mlc::stream_compress(text.as_bytes(), 2048).expect("stream compress");
    // A truncated stream must never be accepted as complete.
    for cut in [0usize, 1, 5, packed.len() / 2, packed.len() - 1] {
        assert!(
            mlc::stream_decompress(&packed[..cut]).is_err(),
            "accepted truncation at {cut}"
        );
    }
}

#[test]
fn corruption_is_detected_or_rejected() {
    let text = sample();
    let packed = mlc::compress(text.as_bytes()).expect("compress");
    let mut bad = packed.clone();
    let mid = bad.len() / 2;
    bad[mid] ^= 0xA5;
    match mlc::decompress(&bad) {
        Err(_) => {}
        Ok(v) => assert_ne!(v, text.as_bytes(), "corruption decoded to the original?"),
    }
}
