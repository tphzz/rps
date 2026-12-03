"""CLI entry point: python -m rps_client_gui"""

from __future__ import annotations

import click

from rps_client_gui.backend import ConnectionConfig


@click.command()
@click.option(
    "--server",
    default=None,
    help="Connect to an already-running rps-server (e.g. localhost:50051)",
)
@click.option(
    "--server-bin",
    default=None,
    help="Path to rps-server binary (auto-detected if not set)",
)
@click.option("--port", default=50051, type=int, help="Server port (default: 50051)")
@click.option(
    "--db",
    default=None,
    help="Database file path (overrides RPS_DB_PATH and platform default)",
)
@click.option("--sample-rate", "-sr", default=48000, type=int, help="Default sample rate")
@click.option("--block-size", "-bs", default=128, type=int, help="Default block size")
@click.option("--channels", "-ch", default=2, type=int, help="Default channel count")
@click.option(
    "--audio-device",
    "-ad",
    default="sdl3",
    help="Default real-time audio device backend (e.g. 'sdl3', or '' for offline)",
)
def main(
    server: str | None,
    server_bin: str | None,
    port: int,
    db: str | None,
    sample_rate: int,
    block_size: int,
    channels: int,
    audio_device: str,
) -> None:
    """Launch the PySide6 RPS Developer Workbench GUI."""
    from rps_client_gui.app import launch_gui

    cfg = ConnectionConfig(
        server_addr=server,
        server_bin=server_bin,
        port=port,
        db=db,
        sample_rate=sample_rate,
        block_size=block_size,
        channels=channels,
        audio_device=audio_device,
    )
    launch_gui(cfg)


if __name__ == "__main__":
    main()
