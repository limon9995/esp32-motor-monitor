"""Database engine, session factory and schema initialisation.

Two backends, chosen by ``DATABASE_URL``:

* empty      -> SQLite file at ``config.DB_PATH`` (local development, LAN mode)
* PostgreSQL -> anything starting with ``postgres://`` / ``postgresql://``
  (hosted deployment: Render's disk is ephemeral, so a 24/7 monitor must keep
  its history in Postgres instead of a file).
"""
import os

from sqlalchemy import create_engine, inspect, text
from sqlalchemy.orm import declarative_base, sessionmaker

from . import config

Base = declarative_base()


def _normalise(url: str) -> str:
    """Accept the DSNs providers hand out (postgres://, postgresql://) as-is."""
    if url.startswith("postgres://"):
        url = "postgresql://" + url[len("postgres://") :]
    if url.startswith("postgresql://"):
        url = "postgresql+psycopg2://" + url[len("postgresql://") :]
    return url


DATABASE_URL = _normalise(config.DATABASE_URL.strip()) if config.DATABASE_URL else ""
IS_SQLITE = not DATABASE_URL

if IS_SQLITE:
    os.makedirs(os.path.dirname(os.path.abspath(config.DB_PATH)), exist_ok=True)
    # check_same_thread=False lets the SQLite connection be used from FastAPI's
    # threadpool. pre_ping keeps long-idle connections healthy.
    engine = create_engine(
        f"sqlite:///{config.DB_PATH}",
        connect_args={"check_same_thread": False},
        pool_pre_ping=True,
    )
else:
    # pool_recycle keeps a managed Postgres (Neon/Supabase) from handing back a
    # connection its pooler already closed.
    engine = create_engine(
        DATABASE_URL,
        pool_pre_ping=True,
        pool_recycle=300,
        pool_size=5,
        max_overflow=5,
    )

SessionLocal = sessionmaker(bind=engine, autoflush=False, autocommit=False)


def get_db():
    """FastAPI dependency that yields a session and always closes it."""
    db = SessionLocal()
    try:
        yield db
    finally:
        db.close()


def init_db() -> None:
    """Create tables if they do not exist, then apply the tiny column migration."""
    from . import models  # noqa: F401  (register models on Base.metadata)

    Base.metadata.create_all(bind=engine)

    # create_all() never alters an existing table, so new columns need a manual
    # ALTER. Keeps the existing measurement history untouched.
    columns = {col["name"] for col in inspect(engine).get_columns("measurements")}
    if "energy_session_wh" not in columns:
        with engine.begin() as conn:
            conn.execute(
                text(
                    "ALTER TABLE measurements "
                    "ADD COLUMN energy_session_wh FLOAT NOT NULL DEFAULT 0.0"
                )
            )
