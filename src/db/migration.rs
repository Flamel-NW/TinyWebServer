use super::{password, pool, validate, INSERT};
use crate::request::credential;
use mysql::{prelude::Queryable, Conn, TxOpts};
use std::collections::HashSet;
use zeroize::Zeroizing;

#[derive(Clone, Copy)]
pub enum Source {
    Form,
    Raw,
}

fn session() -> Result<Conn, &'static str> {
    let mut db = pool::connect()?;
    db.query_drop(
        "SET SESSION wait_timeout = CAST(GREATEST(@@SESSION.wait_timeout, 28800) AS UNSIGNED)",
    )
    .map_err(|_| "Cannot configure migration session timeout")?;
    Ok(db)
}

fn read_rows(
    reader: &mut Conn,
    source: Source,
    mut visit: impl FnMut(&[u8], &[u8]) -> Result<(), &'static str>,
) -> Result<usize, &'static str> {
    let sql = match source {
        Source::Raw => "SELECT CAST(username AS BINARY), CAST(passwd AS BINARY) FROM user_legacy",
        Source::Form => "SELECT username, passwd FROM user_legacy",
    };
    let encoded = matches!(source, Source::Form);
    let mut count = 0;
    const INVALID: &str = "Legacy account has invalid fields or encoding";
    for row in reader
        .query_iter(sql)
        .map_err(|_| "Cannot read user_legacy")?
    {
        let row = row.map_err(|_| "Error reading user_legacy")?;
        let (name, raw) = mysql::from_row_opt::<(Vec<u8>, Vec<u8>)>(row).map_err(|_| INVALID)?;
        let raw = Zeroizing::new(raw);
        let name = credential(&name, encoded).ok_or(INVALID)?;
        let password = credential(&raw, encoded).ok_or(INVALID)?;
        visit(&name, &password)?;
        count += 1;
    }
    Ok(count)
}

pub fn migrate(source: Source) -> Result<(), &'static str> {
    let mut writer = session()?;
    validate(&mut writer)?;
    let first: Option<u8> = writer
        .query_first("SELECT 1 FROM `user` LIMIT 1")
        .map_err(|_| "Cannot check migration target")?;
    if first.is_some() {
        return Err("Migration requires an empty user table");
    }

    let mut reader = session()?;
    reader.query_drop("SET SESSION net_write_timeout = CAST(GREATEST(@@SESSION.net_write_timeout, 28800) AS UNSIGNED)")
        .map_err(|_| "Cannot configure legacy snapshot send timeout")?;
    reader
        .query_drop("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ")
        .and_then(|_| reader.query_drop("START TRANSACTION READ ONLY"))
        .map_err(|_| "Cannot start legacy snapshot")?;
    // 两遍流式读取共享快照。预检只保留用户名，第二遍写入失败时 Transaction 自动回滚。
    let expected = {
        let mut names = HashSet::new();
        read_rows(&mut reader, source, |name, _| {
            if !names.insert(name.to_vec()) {
                return Err("Duplicate username after legacy conversion");
            }
            Ok(())
        })?
    };
    let mut tx = writer
        .start_transaction(TxOpts::default())
        .map_err(|_| "Cannot start user migration")?;
    let written = read_rows(&mut reader, source, |name, password| {
        let hash = password::hash(password).ok_or("Cannot hash password")?;
        tx.exec_drop(INSERT, (name, hash))
            .map_err(|_| "Cannot migrate account")?;
        if tx.affected_rows() != 1 {
            return Err("Cannot migrate account");
        }
        Ok(())
    })?;
    if written != expected {
        return Err("Incomplete legacy snapshot");
    }
    drop(reader);
    tx.commit()
        .map_err(|_| "Migration commit not confirmed. Verify target before retrying.")
}
