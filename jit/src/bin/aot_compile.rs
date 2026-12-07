//! Clean-room parallel ARM64 AOT cross-compiler for SUPERHOT (`UnityPlayer.so`).
//!
//! Maps the user's own local Linux x86-64 `UnityPlayer.so` identically to `runtime/src/elf_loader.c`
//! at `SH_ELF_BASE` (`0x140000000`), compiles all `PT_GNU_EH_FRAME` FDE functions in parallel to
//! optimized `aarch64-linux-android` relocatable machine code (`shjit-v2-aarch64-<sha16>.bin`),
//! and pairs seamlessly with the embedded Cranelift Lazy-JIT fallback for any unharvested targets.

use shjit::cache::{write_aot_bundle, CACHE_VERSION, FLAG_EH};
use shjit::decoder::{decode_function, MappedPe};
use shjit::lower::{aarch64_android_isa, compile_function_for_isa, CompiledCode};
use shjit::sha256::sha256_hex_prefix;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Mutex;
use std::time::Instant;

const SH_ELF_BASE: u64 = 0x0000_0001_4000_0000;

fn rd16(b: &[u8], off: usize) -> u16 {
    u16::from_le_bytes(b[off..off + 2].try_into().unwrap())
}
fn rd32(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes(b[off..off + 4].try_into().unwrap())
}
fn rd64(b: &[u8], off: usize) -> u64 {
    u64::from_le_bytes(b[off..off + 8].try_into().unwrap())
}

fn map_elf64_image(so_path: &Path) -> Result<Vec<u8>, String> {
    let raw = std::fs::read(so_path)
        .map_err(|e| format!("failed to read {}: {e}", so_path.display()))?;
    if raw.len() < 64 || &raw[0..4] != b"\x7fELF" || raw[4] != 2 || rd16(&raw, 18) != 62 {
        return Err(format!("{} is not an x86-64 ELF64 binary", so_path.display()));
    }
    let e_phoff = rd64(&raw, 32) as usize;
    let e_phentsize = rd16(&raw, 54) as usize;
    let e_phnum = rd16(&raw, 56) as usize;

    let mut max_vaddr = 0u64;
    for i in 0..e_phnum {
        let po = e_phoff + i * e_phentsize;
        if po + 56 > raw.len() {
            break;
        }
        let p_type = rd32(&raw, po);
        if p_type == 1 {
            // PT_LOAD
            let p_vaddr = rd64(&raw, po + 16);
            let p_memsz = rd64(&raw, po + 40);
            let end = p_vaddr.saturating_add(p_memsz);
            if end > max_vaddr {
                max_vaddr = end;
            }
        }
    }
    let map_size = ((max_vaddr + 0xFFFF) & !0xFFFF) as usize;
    let mut image = vec![0u8; map_size];
    for i in 0..e_phnum {
        let po = e_phoff + i * e_phentsize;
        if po + 56 > raw.len() {
            break;
        }
        if rd32(&raw, po) == 1 {
            let p_offset = rd64(&raw, po + 8) as usize;
            let p_vaddr = rd64(&raw, po + 16) as usize;
            let p_filesz = rd64(&raw, po + 32) as usize;
            if p_filesz > 0 && p_offset + p_filesz <= raw.len() && p_vaddr + p_filesz <= map_size {
                image[p_vaddr..p_vaddr + p_filesz].copy_from_slice(&raw[p_offset..p_offset + p_filesz]);
            }
        }
    }
    Ok(image)
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 3 {
        eprintln!(
            "Usage: {} <UnityPlayer.so | SUPERHOT dir> <out_dir> [--jobs N] [--limit N]",
            args[0]
        );
        std::process::exit(2);
    }
    let input = PathBuf::from(&args[1]);
    let so_path = if input.is_dir() {
        input.join("UnityPlayer.so")
    } else {
        input
    };
    let out_dir = PathBuf::from(&args[2]);

    let mut jobs = std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(4);
    let mut limit: Option<usize> = None;
    let mut i = 3;
    while i < args.len() {
        match args[i].as_str() {
            "--jobs" if i + 1 < args.len() => {
                jobs = args[i + 1].parse().unwrap_or(jobs).max(1);
                i += 2;
            }
            "--limit" if i + 1 < args.len() => {
                limit = args[i + 1].parse().ok();
                i += 2;
            }
            other => {
                eprintln!("Unknown argument: {other}");
                std::process::exit(2);
            }
        }
    }

    let t0 = Instant::now();
    let image = map_elf64_image(&so_path).unwrap_or_else(|e| {
        eprintln!("[sh-aot] ERROR: {e}");
        std::process::exit(1);
    });
    let pe_sha16 = sha256_hex_prefix(&image, 8);
    let pe = unsafe { MappedPe::from_memory(SH_ELF_BASE, image.as_ptr(), image.len()) };

    let mut targets: Vec<(u64, bool)> = pe
        .pdata
        .iter()
        .map(|&(lo, _)| (lo, pe.is_eh_entry(lo)))
        .collect();
    targets.dedup_by_key(|t| t.0);
    if let Some(lim) = limit {
        targets.truncate(lim);
    }

    let total = targets.len();
    eprintln!(
        "[sh-aot] UnityPlayer.so base=0x{SH_ELF_BASE:x} size=0x{:x} sha16={pe_sha16} funcs={total} jobs={jobs}",
        image.len()
    );

    let isa = aarch64_android_isa();
    let next_idx = AtomicUsize::new(0);
    let ok_count = AtomicUsize::new(0);
    let skip_count = AtomicUsize::new(0);
    let results: Mutex<Vec<(u64, u32, CompiledCode)>> = Mutex::new(Vec::with_capacity(total));

    std::thread::scope(|s| {
        for _ in 0..jobs {
            s.spawn(|| {
                let mut local: Vec<(u64, u32, CompiledCode)> = Vec::with_capacity(1024);
                loop {
                    let start = next_idx.fetch_add(64, Ordering::Relaxed);
                    if start >= total {
                        break;
                    }
                    let end = (start + 64).min(total);
                    for &(va, has_eh) in &targets[start..end] {
                        let Ok(decoded) = decode_function(&pe, va, 0) else {
                            skip_count.fetch_add(1, Ordering::Relaxed);
                            continue;
                        };
                        match compile_function_for_isa(&decoded, 0, true, isa) {
                            Ok(code) => {
                                let flags = if has_eh { FLAG_EH } else { 0 };
                                local.push((va, flags, code));
                                let done = ok_count.fetch_add(1, Ordering::Relaxed) + 1;
                                if done % 10_000 == 0 {
                                    eprintln!(
                                        "[sh-aot] progress: {done}/{total} ({:.1}%) in {:.1}s",
                                        (done as f64) * 100.0 / (total as f64),
                                        t0.elapsed().as_secs_f64()
                                    );
                                }
                            }
                            Err(_) => {
                                skip_count.fetch_add(1, Ordering::Relaxed);
                            }
                        }
                    }
                    if local.len() >= 2048 {
                        results.lock().unwrap().append(&mut local);
                    }
                }
                if !local.is_empty() {
                    results.lock().unwrap().append(&mut local);
                }
            });
        }
    });

    let mut compiled = results.into_inner().unwrap();
    compiled.sort_unstable_by_key(|r| r.0);

    let out_file = out_dir.join(format!("shjit-v{CACHE_VERSION}-aarch64-{pe_sha16}.bin"));
    let bytes = write_aot_bundle(&out_file, image.len() as u64, &compiled).unwrap_or_else(|e| {
        eprintln!("[sh-aot] ERROR writing {}: {e}", out_file.display());
        std::process::exit(1);
    });

    eprintln!(
        "[sh-aot] DONE: compiled={} skipped={} (Lazy-JIT fallback) size={:.2} MiB time={:.1}s -> {}",
        compiled.len(),
        skip_count.load(Ordering::Relaxed),
        (bytes as f64) / (1024.0 * 1024.0),
        t0.elapsed().as_secs_f64(),
        out_file.display()
    );
}
