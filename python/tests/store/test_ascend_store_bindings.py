import ctypes

import pytest


@pytest.fixture
def native_store():
    return pytest.importorskip("mooncake._store")


def test_replication_config_round_trips_explicit_nof_counts(native_store):
    config = native_store.ReplicateConfig()
    assert config.replica_counts_explicit is False

    config.replica_num = 0
    config.nof_replica_num = 2
    config.replica_counts_explicit = True

    assert config.replica_num == 0
    assert config.nof_replica_num == 2
    assert config.replica_counts_explicit is True


def test_ascend_capabilities_match_the_build_modes(native_store):
    store = native_store.MooncakeDistributedStore()
    capabilities = store.get_ascend_transfer_capabilities()

    assert capabilities["api_version"] == 1
    assert capabilities["complete_object_only"] is True
    for mode in (
        "data_staging",
        "parameter_direct",
        "nof",
        "data_staging_nof_host_buffers",
    ):
        assert type(capabilities[mode]) is bool
    assert capabilities["data_staging_nof_host_buffers"] == (
        capabilities["data_staging"] and capabilities["nof"]
    )


def test_register_host_pool_requires_initialized_store(native_store):
    store = native_store.MooncakeDistributedStore()
    host_buffer = ctypes.create_string_buffer(4096)

    assert store.register_host_pool(ctypes.addressof(host_buffer), len(host_buffer)) < 0
