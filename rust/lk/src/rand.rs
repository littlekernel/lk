//! Random numbers.
//!
//! LK's cryptographic generator (see `docs/random.md`), as generators for the `rand_core` traits.
//! That is the interface the crates that consume randomness take, `rand` with its distributions
//! among them.
//!
//! - [`SysRng`] fails until the system has had a proper seed. It is marked for cryptographic use,
//!   so this is the one for keys.
//! - [`Arc4Random`] always has an answer, but one that can be guessed if nothing ever seeded the
//!   system. It is not marked for cryptographic use for that reason.
//
// Copyright (c) 2026 Travis Geiselbrecht
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

use core::convert::Infallible;
use core::fmt;

pub use rand_core::{self, CryptoRng, Rng, TryCryptoRng, TryRng};

/// The system has no source of entropy, or none has been seen yet.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NotSeeded;

impl fmt::Display for NotSeeded {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("random number generator is not seeded")
    }
}

impl core::error::Error for NotSeeded {}

/// The system generator, once it is seeded: `getentropy()`.
#[derive(Clone, Copy, Debug, Default)]
pub struct SysRng;

impl TryRng for SysRng {
    type Error = NotSeeded;

    fn try_next_u32(&mut self) -> Result<u32, NotSeeded> {
        let mut buf = [0; 4];
        self.try_fill_bytes(&mut buf)?;
        Ok(u32::from_ne_bytes(buf))
    }

    fn try_next_u64(&mut self) -> Result<u64, NotSeeded> {
        let mut buf = [0; 8];
        self.try_fill_bytes(&mut buf)?;
        Ok(u64::from_ne_bytes(buf))
    }

    fn try_fill_bytes(&mut self, dst: &mut [u8]) -> Result<(), NotSeeded> {
        for chunk in dst.chunks_mut(sys::GETENTROPY_MAX as usize) {
            // SAFETY: the pointer and length are those of a live, exclusive slice.
            let ret = unsafe { sys::getentropy(chunk.as_mut_ptr().cast(), chunk.len()) };
            if ret != 0 {
                return Err(NotSeeded);
            }
        }
        Ok(())
    }
}

impl TryCryptoRng for SysRng {}

/// The system generator, seeded or not: `arc4random()`.
#[derive(Clone, Copy, Debug, Default)]
pub struct Arc4Random;

impl TryRng for Arc4Random {
    type Error = Infallible;

    fn try_next_u32(&mut self) -> Result<u32, Infallible> {
        // SAFETY: takes no arguments and does its own locking.
        Ok(unsafe { sys::arc4random() })
    }

    fn try_next_u64(&mut self) -> Result<u64, Infallible> {
        let mut buf = [0; 8];
        self.try_fill_bytes(&mut buf)?;
        Ok(u64::from_ne_bytes(buf))
    }

    fn try_fill_bytes(&mut self, dst: &mut [u8]) -> Result<(), Infallible> {
        // SAFETY: the pointer and length are those of a live, exclusive slice.
        unsafe { sys::arc4random_buf(dst.as_mut_ptr().cast(), dst.len()) };
        Ok(())
    }
}

/// A number below `upper_bound`, all of them equally likely. 0 if `upper_bound` is 0.
pub fn uniform(upper_bound: u32) -> u32 {
    // SAFETY: any value is valid, and it does its own locking.
    unsafe { sys::arc4random_uniform(upper_bound) }
}

/// True once the system generator has had a proper seed.
pub fn is_seeded() -> bool {
    // SAFETY: takes no arguments and does its own locking.
    unsafe { sys::rand_is_seeded() }
}

/// Give the system generator a seed from a source that is good for cryptographic use. It takes at
/// least `RAND_SEED_SIZE` (32) bytes in one call to count.
pub fn add_seed(seed: &[u8]) {
    // SAFETY: the pointer and length are those of a live slice, which is only read.
    unsafe { sys::rand_add_seed(seed.as_ptr().cast(), seed.len()) }
}

/// Mix data that somebody could know or guess into the system generator, such as a serial number.
pub fn add_entropy(data: &[u8]) {
    // SAFETY: the pointer and length are those of a live slice, which is only read.
    unsafe { sys::rand_add_entropy(data.as_ptr().cast(), data.len()) }
}
