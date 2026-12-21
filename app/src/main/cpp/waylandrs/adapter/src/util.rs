//! pNext chain walking, C strings and extension-list helpers.

use ash::vk;
use std::ffi::{c_char, c_void, CStr};

/// Iterate a const pNext chain.
///
/// # Safety
/// `p` must be NULL or a valid Vulkan structure chain.
pub unsafe fn chain_iter(p: *const c_void) -> impl Iterator<Item = *const vk::BaseInStructure<'static>> {
    let mut cur = p as *const vk::BaseInStructure<'static>;
    std::iter::from_fn(move || {
        if cur.is_null() {
            None
        } else {
            let here = cur;
            // SAFETY: caller guarantees a valid chain.
            cur = unsafe { (*cur).p_next };
            Some(here)
        }
    })
}

/// Iterate a mutable (output) pNext chain.
///
/// # Safety
/// `p` must be NULL or a valid Vulkan output structure chain.
pub unsafe fn chain_iter_mut(p: *mut c_void) -> impl Iterator<Item = *mut vk::BaseOutStructure<'static>> {
    let mut cur = p as *mut vk::BaseOutStructure<'static>;
    std::iter::from_fn(move || {
        if cur.is_null() {
            None
        } else {
            let here = cur;
            // SAFETY: caller guarantees a valid chain.
            cur = unsafe { (*cur).p_next };
            Some(here)
        }
    })
}

/// First structure of type `T` in a const chain.
///
/// # Safety
/// `p` must be NULL or a valid chain; the found struct must really be a `T` (its sType says so).
pub unsafe fn find<'a, T: vk::TaggedStructure>(p: *const c_void) -> Option<&'a T> {
    // SAFETY: forwarded caller guarantees.
    unsafe {
        chain_iter(p).find(|s| (**s).s_type == T::STRUCTURE_TYPE).map(|s| &*(s as *const T))
    }
}

/// `char[N]` -> &str (lossy at the first NUL).
#[allow(clippy::unnecessary_cast)] // c_char is i8 on some targets
pub fn cstr_array(a: &[c_char]) -> String {
    let bytes: Vec<u8> = a.iter().take_while(|c| **c != 0).map(|c| *c as u8).collect();
    String::from_utf8_lossy(&bytes).into_owned()
}

/// Write `s` into a fixed `char[N]`, NUL-terminated, truncated.
pub fn set_cstr_array(a: &mut [c_char], s: &str) {
    let n = a.len().saturating_sub(1).min(s.len());
    for (i, b) in s.as_bytes()[..n].iter().enumerate() {
        a[i] = *b as c_char;
    }
    if let Some(z) = a.get_mut(n) {
        *z = 0;
    }
    for c in a.iter_mut().skip(n + 1) {
        *c = 0;
    }
}

pub fn ext(name: &CStr, spec: u32) -> vk::ExtensionProperties {
    let mut p = vk::ExtensionProperties { spec_version: spec, ..Default::default() };
    set_cstr_array(&mut p.extension_name, name.to_str().unwrap_or(""));
    p
}

pub fn ext_name(p: &vk::ExtensionProperties) -> String {
    cstr_array(&p.extension_name)
}

/// The usual two-call enumeration into an app array.
///
/// # Safety
/// `count` must be valid; `out` NULL or valid for `*count` elements.
pub unsafe fn fill_out<T: Copy>(src: &[T], count: *mut u32, out: *mut T) -> vk::Result {
    if count.is_null() {
        return vk::Result::ERROR_INITIALIZATION_FAILED;
    }
    // SAFETY: caller guarantees count/out validity.
    unsafe {
        if out.is_null() {
            *count = src.len() as u32;
            return vk::Result::SUCCESS;
        }
        let n = (*count as usize).min(src.len());
        std::ptr::copy_nonoverlapping(src.as_ptr(), out, n);
        *count = n as u32;
        if n < src.len() {
            vk::Result::INCOMPLETE
        } else {
            vk::Result::SUCCESS
        }
    }
}

/// Names from a `const char *const *` array.
///
/// # Safety
/// `names` must be valid for `n` NUL-terminated strings (or n == 0).
pub unsafe fn names(names: *const *const c_char, n: u32) -> Vec<String> {
    if names.is_null() || n == 0 {
        return Vec::new();
    }
    // SAFETY: caller guarantees the array.
    unsafe {
        std::slice::from_raw_parts(names, n as usize)
            .iter()
            .filter(|p| !p.is_null())
            .map(|p| CStr::from_ptr(*p).to_string_lossy().into_owned())
            .collect()
    }
}

pub fn version_str(v: u32) -> String {
    format!("{}.{}.{}", vk::api_version_major(v), vk::api_version_minor(v), vk::api_version_patch(v))
}

pub fn page_size() -> usize {
    // SAFETY: plain sysconf.
    let p = unsafe { libc::sysconf(libc::_SC_PAGESIZE) };
    if p > 0 {
        p as usize
    } else {
        4096
    }
}

/// Cast a Rust function to the loader's PFN_vkVoidFunction.
macro_rules! pfn {
    ($f:expr) => {{
        let p = $f as usize;
        // SAFETY: the loader casts it back to the command's real signature.
        Some(unsafe { std::mem::transmute::<usize, unsafe extern "system" fn()>(p) })
    }};
}
pub(crate) use pfn;

/// usize (0 = none) -> PFN_vkVoidFunction.
pub fn to_pfn(p: usize) -> vk::PFN_vkVoidFunction {
    if p == 0 {
        None
    } else {
        // SAFETY: p is a function address obtained from a driver or a stub.
        Some(unsafe { std::mem::transmute::<usize, unsafe extern "system" fn()>(p) })
    }
}

pub fn from_pfn(p: vk::PFN_vkVoidFunction) -> usize {
    p.map(|f| f as usize).unwrap_or(0)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cstr_arrays() {
        let mut a = [0 as c_char; 8];
        set_cstr_array(&mut a, "Wrapper(Adreno)");
        assert_eq!(cstr_array(&a), "Wrapper");
        set_cstr_array(&mut a, "ab");
        assert_eq!(cstr_array(&a), "ab");
        assert_eq!(a[3], 0);
    }

    #[test]
    fn enumeration() {
        let src = [1u32, 2, 3];
        let mut n = 0u32;
        // SAFETY: valid pointers.
        unsafe {
            assert_eq!(fill_out(&src, &mut n, std::ptr::null_mut()), vk::Result::SUCCESS);
            assert_eq!(n, 3);
            let mut out = [0u32; 2];
            n = 2;
            assert_eq!(fill_out(&src, &mut n, out.as_mut_ptr()), vk::Result::INCOMPLETE);
            assert_eq!(out, [1, 2]);
        }
    }
}
