"""Construct and relocate version 2 mail server fixtures (test tooling only)."""

from copy import deepcopy
import json
import os
from pathlib import Path


def server_config(protocol, listeners, *, transport=None, options=None, **runtime):
    """Build the protocol document; pass protocol-specific settings as options."""
    config = {'config_version': 2, 'protocol': protocol, 'transport': transport or {},
              'listeners': listeners, **runtime}
    if options is not None or protocol == 'smtp':
        config[protocol] = options or {}
    return config


def resources_config(**settings):
    return {'config_version': 2, **settings}


def write_json(path, document):
    Path(path).write_text(json.dumps(document, indent=2) + '\n', encoding='utf-8')


def write_server_config(path, config, resources, *, resources_path=None):
    """Write the two documents, resolving resources_file from the protocol file."""
    path = Path(path)
    resources_path = Path(resources_path) if resources_path is not None else path.with_suffix('.resources.json')
    write_json(resources_path, resources)
    write_json(path, {**config, 'resources_file': os.path.relpath(resources_path, path.parent)})


def read_json(path):
    return json.loads(Path(path).read_text(encoding='utf-8'))


def read_server_config(path):
    """Read an existing v2 pair as documents ready to relocate into a test directory."""
    path = Path(path).resolve()
    config = read_json(path)
    if config.get('config_version') != 2:
        raise ValueError(f'{path}: expected version 2 protocol config')
    resources_path = path.parent / config.pop('resources_file')
    resources = read_json(resources_path)
    if resources.get('config_version') != 2:
        raise ValueError(f'{resources_path}: expected version 2 resources config')
    return rebase_server_config(config, path.parent), rebase_resources(resources, resources_path.parent)


def _rebase(document, base, *keys):
    for key in keys:
        if document.get(key):
            document[key] = str((base / document[key]).resolve())


def rebase_server_config(config, base):
    config = deepcopy(config)
    _rebase(config['transport'], base, 'certFile', 'keyFile', 'dhFile', 'log_file')
    options = config.get(config['protocol'], {})
    _rebase(options.get('outbound', {}).get('dkim', {}), base, 'private_key_file')
    _rebase(options.get('inbound_spool', {}), base, 'journal_root')
    return config


def rebase_resources(resources, base):
    resources = deepcopy(resources)
    _rebase(resources, base, 'db_config_file', 'router_config_file')
    storage = resources.get('storage', {})
    _rebase(storage.get('local', {}), base, 'mail_path', 'attachment_path')
    _rebase(storage.get('local_segment', {}), base, 'root')
    distributed = storage.get('distributed', {})
    if 'roots' in distributed:
        distributed['roots'] = [str((base / root).resolve()) for root in distributed['roots']]
    for source in storage.get('body_routing', {}).get('sources', []):
        _rebase(source, base, 'root')
    return resources
