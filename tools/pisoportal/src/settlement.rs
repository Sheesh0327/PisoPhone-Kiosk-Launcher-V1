//! Write-ahead record for a coin window. One record is enough because Core serializes money writes and completes
//! this record before another writer can change the roll, vouchers or ledger. The box ACK stays outside the transaction.
use crate::config::Config;
use crate::{ledger, roll, util, voucher};
use std::{fs, io};

pub enum Credit {
    Access(roll::Mode, roll::Entry),
    Voucher { batch: voucher::Batch, hash: String, existing: bool },
}

pub struct Payment {
    pub sid: String,
    pub at: u64,
    pub pulses: u32,
    pub minutes: u32,
    pub total: u32,
    pub credit: Credit,
    append: Option<ledger::AppendPosition>,
}

fn path(cfg: &Config) -> String {
    format!("{}/payment.pending", cfg.data_dir)
}

/// A failed stat is treated as pending so it cannot let another writer overtake a payment.
pub fn pending(cfg: &Config) -> bool {
    !matches!(fs::metadata(path(cfg)), Err(e) if e.kind() == io::ErrorKind::NotFound)
}

impl Payment {
    pub fn new(sid: &str, at: u64, pulses: u32, minutes: u32, total: u32, credit: Credit) -> Self {
        Self { sid: sid.into(), at, pulses, minutes, total, credit, append: None }
    }

    pub fn load(cfg: &Config) -> io::Result<Option<Self>> {
        match fs::read_to_string(path(cfg)) {
            Ok(text) => Self::parse(&text).map(Some).ok_or_else(|| io::Error::new(io::ErrorKind::InvalidData, "invalid payment journal")),
            Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(None),
            Err(e) => Err(e),
        }
    }

    fn parse(text: &str) -> Option<Self> {
        let mut lines = text.lines();
        let mut header = lines.next()?.split_whitespace();
        if header.next()? != "payment-v1" {
            return None;
        }
        let sid = header.next()?;
        let at = header.next()?.parse().ok()?;
        let pulses = header.next()?.parse().ok()?;
        let minutes = header.next()?.parse().ok()?;
        let total = header.next()?.parse().ok()?;
        if !util::valid_sid(sid) || pulses > total || total > crate::core::MAX_PULSES {
            return None;
        }
        let row = lines.next()?;
        let credit = match header.next()? {
            kind @ ("vbuy" | "voucher-existing") => {
                let existing = kind == "voucher-existing";
                let hash = header.next()?;
                let batch = voucher::Batch::parse(row)?;
                if batch.line() != row
                    || !batch.bought()
                    || batch.count != 1
                    || hash.len() != 16
                    || !hash.bytes().all(|b| b.is_ascii_hexdigit())
                {
                    return None;
                }
                Credit::Voucher { batch, hash: hash.into(), existing }
            }
            kind => {
                let mode = roll::Mode::parse(kind)?;
                let entry = roll::Entry::parse(row)?;
                if entry.line() != row || entry.wid.is_empty() || entry.wf != 1 {
                    return None;
                }
                Credit::Access(mode, entry)
            }
        };
        let append = match lines.next() {
            Some(line) => Some(ledger::AppendPosition::parse(line)?),
            None => None,
        };
        if header.next().is_some() || lines.next().is_some() {
            return None;
        }
        Some(Self { sid: sid.into(), at, pulses, minutes, total, credit, append })
    }

    pub fn save(&self, cfg: &Config) -> io::Result<()> {
        let mut text = format!("payment-v1 {} {} {} {} {} ", self.sid, self.at, self.pulses, self.minutes, self.total);
        match &self.credit {
            Credit::Access(mode, entry) => text.push_str(&format!("{}\n{}\n", mode.as_str(), entry.line())),
            Credit::Voucher { batch, hash, existing } => {
                let marker = if *existing { "voucher-existing" } else { "vbuy" };
                text.push_str(&format!("{marker} {hash}\n{}\n", batch.line()));
            }
        }
        if let Some(append) = &self.append {
            text.push_str(&append.line());
            text.push('\n');
        }
        util::write_atomic_private(&path(cfg), text.as_bytes())
    }

    /// Apply only the saved entitlement and ledger row. Save the cumulative count before making the window eligible for ACK.
    pub fn finish(&mut self, cfg: &Config) -> io::Result<Option<(String, u64)>> {
        let (plan, kind, code) = match &self.credit {
            Credit::Access(mode, entry) => {
                let roll_path = cfg.roll_path();
                let mut entries = roll::load_for_write(&roll_path)?;
                if roll::apply_mint(&mut entries, mode, entry) {
                    roll::save(&roll_path, &entries)?;
                }
                (entry.plan.as_str(), (*mode != roll::Mode::Dup).then(|| mode.as_str()), None)
            }
            Credit::Voucher { batch, hash, existing } => {
                let code = voucher::apply_issue(&cfg.data_dir, batch, hash, *existing).map_err(io::Error::other)?;
                (batch.plan.as_str(), (!*existing).then_some("vbuy"), Some((code, batch.expires)))
            }
        };
        if let Some(kind) = kind {
            let revenue = cfg.revenue_path();
            if self.append.is_none() {
                self.append = Some(ledger::prepare_append(&revenue, self.at)?);
                self.save(cfg)?;
            }
            if let Some(append) = &self.append {
                ledger::finish_append(&revenue, append, self.at, plan, self.pulses, self.minutes, kind)?;
            }
        }
        let marker = format!("recorded {}\n", self.total);
        util::write_atomic(&format!("{}/{}.rec", cfg.open_dir(), self.sid), marker.as_bytes())?;
        fs::remove_file(path(cfg))?;
        if let Ok(dir) = fs::File::open(&cfg.data_dir) {
            let _ = dir.sync_all();
        }
        Ok(code)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::pricing::Plan;
    use std::io::Write;

    const SID: &str = "1234567890abcdef1234567890abcdef";
    const WID: &str = "abcd0123abcd0123abcd0123abcd0123";
    const MAC: &str = "aa:bb:cc:00:00:01";
    const NOW: u64 = 1_760_000_000;

    fn config() -> Config {
        let mut cfg = Config::from_map(std::collections::HashMap::new());
        cfg.data_dir = std::env::temp_dir().join(format!("pisoportal-payment-{}", util::random_hex(16))).to_string_lossy().into_owned();
        fs::create_dir_all(&cfg.data_dir).unwrap();
        cfg
    }

    fn access(cfg: &Config) -> Payment {
        let entries = roll::load_for_write(&cfg.roll_path()).unwrap();
        let (mode, entry) = roll::plan_mint(&entries, NOW, MAC, WID, Plan::Hyper, 3, 18, 0, 0, false).unwrap();
        Payment::new(SID, NOW, 3, 18, 3, Credit::Access(mode, entry))
    }

    fn marker(cfg: &Config) -> String {
        format!("{}/{}.rec", cfg.open_dir(), SID)
    }

    #[test]
    fn access_recovery_survives_roll_ledger_and_marker_failures() {
        let cfg = config();
        let roll_path = cfg.roll_path();
        let revenue = cfg.revenue_path();
        roll::mint(&roll_path, NOW - 5, MAC, "previous", Plan::Hyper, 2, 12, 0, 0, false).unwrap();
        access(&cfg).save(&cfg).unwrap();
        let roll_tmp = format!("{roll_path}.tmp");
        let marker_tmp = format!("{}.tmp", marker(&cfg));
        fs::create_dir(&roll_tmp).unwrap();
        assert!(Payment::load(&cfg).unwrap().unwrap().finish(&cfg).is_err());
        assert_eq!(roll::load(&roll_path)[0].tl, 12);
        assert!(!std::path::Path::new(&revenue).exists());
        fs::remove_dir(&roll_tmp).unwrap();

        fs::create_dir(&revenue).unwrap();
        assert!(Payment::load(&cfg).unwrap().unwrap().finish(&cfg).is_err());
        assert_eq!(roll::load(&roll_path)[0].tl, 30);
        assert!(!std::path::Path::new(&marker(&cfg)).exists());
        fs::remove_dir(&revenue).unwrap();

        fs::create_dir_all(&marker_tmp).unwrap();
        assert!(Payment::load(&cfg).unwrap().unwrap().finish(&cfg).is_err());
        assert_eq!(ledger::verify(&revenue), Ok((1, 3)));
        assert!(fs::read_to_string(&revenue).unwrap().contains(",hyper,3,18,topup,"));
        fs::remove_dir(&marker_tmp).unwrap();

        assert!(Payment::load(&cfg).unwrap().unwrap().finish(&cfg).unwrap().is_none());
        assert_eq!(roll::load(&roll_path)[0].tl, 30);
        assert_eq!(ledger::verify(&revenue), Ok((1, 3)));
        assert_eq!(fs::read_to_string(marker(&cfg)).unwrap(), "recorded 3\n");
        assert!(!pending(&cfg));
        fs::remove_dir_all(&cfg.data_dir).unwrap();
    }

    #[test]
    fn voucher_retry_uses_the_original_code_after_interrupted_batch_write() {
        let cfg = config();
        let (batch, hash, existing) = voucher::plan_issue(&cfg.data_dir, NOW, MAC, WID, "hyper", 18, 3).unwrap();
        Payment::new(SID, NOW, 3, 18, 3, Credit::Voucher { batch, hash, existing }).save(&cfg).unwrap();
        let batch_tmp = format!("{}/voucher_batches.txt.tmp", cfg.data_dir);
        fs::create_dir(&batch_tmp).unwrap();
        assert!(Payment::load(&cfg).unwrap().unwrap().finish(&cfg).is_err());
        let code_path = format!("{}/voucher_codes.txt", cfg.data_dir);
        let prepared_code = fs::read_to_string(&code_path).unwrap();
        assert_eq!(prepared_code.lines().count(), 1);
        assert!(voucher::for_device(&cfg.data_dir, NOW, MAC).is_empty());
        assert!(!std::path::Path::new(&marker(&cfg)).exists());
        fs::remove_dir(&batch_tmp).unwrap();

        let (code, _) = Payment::load(&cfg).unwrap().unwrap().finish(&cfg).unwrap().unwrap();
        assert_eq!(fs::read_to_string(code_path).unwrap(), prepared_code);
        assert_eq!(voucher::lookup(&cfg.data_dir, NOW, &code).unwrap().0.wid, WID);
        assert_eq!(voucher::for_device(&cfg.data_dir, NOW, MAC).len(), 1);
        assert_eq!(ledger::verify(&cfg.revenue_path()), Ok((1, 3)));
        assert_eq!(fs::read_to_string(marker(&cfg)).unwrap(), "recorded 3\n");
        assert!(!pending(&cfg));
        fs::remove_dir_all(&cfg.data_dir).unwrap();
    }

    #[test]
    fn replay_completes_a_torn_ledger_row_at_the_saved_position() {
        let cfg = config();
        let revenue = cfg.revenue_path();
        ledger::append(&revenue, NOW - 1, "hyper", 2, 12, "new").unwrap();
        let mut payment = access(&cfg);
        let pos = ledger::prepare_append(&revenue, NOW).unwrap();
        let row = format!("{NOW},hyper,3,18,new");
        let full = format!("{row},{}\n", ledger::chain(&pos.previous, &row));
        let offset = pos.offset;
        payment.append = Some(pos);
        payment.save(&cfg).unwrap();
        let mut file = fs::OpenOptions::new().append(true).open(&revenue).unwrap();
        file.write_all(b"different row").unwrap();
        assert!(Payment::load(&cfg).unwrap().unwrap().finish(&cfg).is_err());
        assert!(fs::read_to_string(&revenue).unwrap().ends_with("different row"));
        assert!(!std::path::Path::new(&marker(&cfg)).exists());
        file.set_len(offset).unwrap();
        file.write_all(&full.as_bytes()[..20]).unwrap();

        Payment::load(&cfg).unwrap().unwrap().finish(&cfg).unwrap();
        assert_eq!(ledger::verify(&revenue), Ok((2, 5)));
        assert!(fs::read_to_string(&revenue).unwrap().ends_with(&full));
        assert_eq!(roll::load(&cfg.roll_path())[0].tl, 18);
        assert!(!pending(&cfg));
        fs::remove_dir_all(&cfg.data_dir).unwrap();
    }
}
