mod migration;
mod password;
mod pool;

pub use migration::{migrate, Source};

use crate::request::Credentials;
use mysql::{prelude::Queryable, Conn};

const INSERT: &str = "INSERT INTO `user` (username, password_hash) VALUES (?, ?)";

fn validate(db: &mut Conn) -> Result<(), &'static str> {
    password::init()?;
    db.query_drop("SELECT username, password_hash FROM `user` LIMIT 0")
        .map_err(|_| {
            "Cannot read user table (username, password_hash). Check schema and grants."
        })?;
    let row: Option<u8> = db
        .query_first(include_str!("validate.sql"))
        .map_err(|_| "Cannot check user table constraints")?;
    row.map(|_| ())
        .ok_or("Incompatible user table. See cgi-mysql/schema.sql")
}

pub struct Users(pool::Pool);

#[derive(Debug, PartialEq, Eq)]
pub enum Failure {
    Unavailable,
    Internal,
}

impl Users {
    pub fn open(capacity: usize) -> Result<Self, &'static str> {
        pool::Pool::open(capacity).map(Self)
    }

    pub fn stop(&self) {
        self.0.stop();
    }

    // 哈希计算不占用数据库连接。写入结果不明时不会自动重试。
    pub fn register(&self, fields: &Credentials) -> Result<bool, Failure> {
        if self.0.stopped() {
            return Err(Failure::Unavailable);
        }
        let hash = password::hash(&fields.password).ok_or(Failure::Internal)?;
        let result = self
            .0
            .run(|db| {
                db.exec_drop(INSERT, (&fields.name, hash))?;
                Ok(db.affected_rows())
            })
            .ok_or(Failure::Unavailable)?;
        match result {
            Ok(1) => Ok(true),
            Err(mysql::Error::MySqlError(e)) if e.code == 1062 => Ok(false),
            _ => Err(Failure::Internal),
        }
    }

    pub fn login(&self, fields: &Credentials) -> Result<bool, Failure> {
        let hash: Option<Vec<u8>> = self
            .0
            .run(|db| {
                db.exec_first_opt(
                    "SELECT password_hash FROM `user` WHERE username = ?",
                    (&fields.name,),
                )?
                .transpose()
                .map_err(mysql::Error::from)
            })
            .ok_or(Failure::Unavailable)?
            .map_err(|_| Failure::Internal)?;
        match hash {
            Some(hash) => password::verify(&hash, &fields.password).ok_or(Failure::Internal),
            None => Ok(false),
        }
    }
}
