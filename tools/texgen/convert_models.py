# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Downloads the models of texgen/models.json and converts them to ONNX.

    convert_models.py <models.json> <out dir> <set or ids, comma separated>

Their authors publish PyTorch weights; the texture generator runs ONNX. A set is "default" (what
the fast and the quality profile use), "all", or model ids. Needs torch, spandrel,
spandrel_extra_arches and onnx: tools/texgen/install-texgen.ps1 -Models makes a venv with them.

    <out dir>/.src/<file>.pth    the download, checked against the registry's SHA-256
    <out dir>/<file>.onnx        what the registry's "file" names

A model with "exportTile" is exported with a fixed input of that size: a transformer fails on
DirectML with dynamic axes, and DySample keeps the sampling grid of the size it was traced with.
"""
import hashlib
import json
import os
import sys
import urllib.request


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as file:
        for block in iter(lambda: file.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def wanted(registry, names):
    if 'all' in names:
        return registry['models']
    ids = set(names)
    if 'default' in names:
        for profile in ('fast', 'quality'):
            ids.update(registry['profiles'].get(profile, {}).values())
    known = {model['id'] for model in registry['models']}
    for name in sorted(ids - known - {'default', 'classic'}):
        print('no model "%s" in the registry' % name)
    return [model for model in registry['models'] if model['id'] in ids]


def fetch(model, folder):
    url = model['source']
    path = os.path.join(folder, url.rsplit('/', 1)[1])
    if not os.path.exists(path):
        print('%s: downloading %s' % (model['id'], url), flush=True)
        urllib.request.urlretrieve(url, path + '.part')
        os.replace(path + '.part', path)
    got = sha256(path)
    if got != model['sha256'].lower():
        os.remove(path)
        raise RuntimeError('SHA-256 %s, expected %s' % (got, model['sha256']))
    return path


def export(model, source, out):
    import torch
    import spandrel
    # spandrel reads the weights with a restricted unpickler: no code of the file runs
    loaded = spandrel.ModelLoader().load_from_file(source)
    if loaded.scale != model.get('scale', 1) or loaded.input_channels != model.get('channels', 3):
        raise RuntimeError('the weights are x%d with %d channels, the registry says otherwise' % (loaded.scale, loaded.input_channels))
    net = loaded.model.eval()
    tile = model.get('exportTile', 0)
    dummy = torch.rand(1, loaded.input_channels, tile or 64, tile or 64)
    axes = None if tile else {'input': {0: 'n', 2: 'h', 3: 'w'}, 'output': {0: 'n', 2: 'h', 3: 'w'}}
    torch.onnx.export(net, dummy, out + '.part', opset_version=17, input_names=['input'], output_names=['output'],
                      dynamic_axes=axes, dynamo=False)
    os.replace(out + '.part', out)


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    with open(sys.argv[1], encoding='utf-8') as file:
        registry = json.load(file)
    out_dir = os.path.abspath(sys.argv[2])
    sources = os.path.join(out_dir, '.src')
    os.makedirs(sources, exist_ok=True)

    import spandrel_extra_arches
    spandrel_extra_arches.install()

    failed = 0
    for model in wanted(registry, [name.strip() for name in sys.argv[3].split(',') if name.strip()]):
        out = os.path.join(out_dir, model['file'])
        if os.path.exists(out):
            print('%s: %s is there' % (model['id'], model['file']))
            continue
        try:
            export(model, fetch(model, sources), out)
            print('%s: %s, %d bytes' % (model['id'], model['file'], os.path.getsize(out)), flush=True)
        except Exception as error:
            failed += 1
            print('%s: FAILED, %s: %s' % (model['id'], type(error).__name__, str(error)[:300]), flush=True)
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
