use std::ffi::{c_char, c_int};

#[link(name = "sodium")]
unsafe extern "C" {
    fn sodium_init() -> c_int;
    fn crypto_pwhash_strbytes() -> usize;
    fn crypto_pwhash_alg_argon2id13() -> c_int;
    fn crypto_pwhash_opslimit_interactive() -> usize;
    fn crypto_pwhash_memlimit_interactive() -> usize;
    fn crypto_pwhash_str_alg(
        out: *mut c_char,
        password: *const c_char,
        len: u64,
        ops: u64,
        memory: usize,
        alg: c_int,
    ) -> c_int;
    fn crypto_pwhash_str_verify(hash: *const c_char, password: *const c_char, len: u64) -> c_int;
}

const SIZE: usize = 128;

pub(super) fn init() -> Result<(), &'static str> {
    // SAFETY: 两个函数不接受指针。启动时检查当前库所需的输出空间。
    if unsafe { sodium_init() < 0 || crypto_pwhash_strbytes() != SIZE } {
        return Err("Cannot initialize libsodium");
    }
    Ok(())
}

pub(super) fn hash(password: &[u8]) -> Option<Vec<u8>> {
    let mut out = [0u8; SIZE];
    // SAFETY: init 已校验缓冲区大小，密码切片在调用期间有效，长度按字节传入。
    let rc = unsafe {
        crypto_pwhash_str_alg(
            out.as_mut_ptr().cast(),
            password.as_ptr().cast(),
            password.len() as u64,
            crypto_pwhash_opslimit_interactive() as u64,
            crypto_pwhash_memlimit_interactive(),
            crypto_pwhash_alg_argon2id13(),
        )
    };
    if rc != 0 {
        return None;
    }
    Some(out[..out.iter().position(|b| *b == 0)?].to_vec())
}

pub(super) fn verify(hash: &[u8], password: &[u8]) -> Option<bool> {
    if hash.is_empty() || hash.len() >= SIZE || hash.contains(&0) {
        return None;
    }
    let mut encoded = [0u8; SIZE];
    encoded[..hash.len()].copy_from_slice(hash);
    // SAFETY: encoded 以 NUL 结尾，密码按有效切片长度读取。
    Some(unsafe {
        crypto_pwhash_str_verify(
            encoded.as_ptr().cast(),
            password.as_ptr().cast(),
            password.len() as u64,
        ) == 0
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn salted_round_trip() {
        init().unwrap();
        let sample = std::process::id().to_ne_bytes();
        let encoded = hash(&sample).unwrap();
        assert!(encoded.starts_with(b"$argon2id$"));
        assert_ne!(encoded, hash(&sample).unwrap());
        assert_eq!(verify(&encoded, &sample), Some(true));
        assert_eq!(verify(&encoded, &[]), Some(false));
        assert_eq!(verify(&[b'x'; SIZE], &sample), None);
    }
}
