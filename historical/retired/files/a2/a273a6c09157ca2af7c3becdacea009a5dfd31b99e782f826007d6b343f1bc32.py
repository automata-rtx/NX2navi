from pathlib import Path
p=Path('build/private-compute-descriptors/fixtures.py')
s=p.read_text()
s=s.replace('''    descriptor_consumed++;
}''''''','''    if (!deferred_binding) descriptor_consumed++;
}''''''')
s=s.replace('''    assert(!descriptor_prepared++ && !descriptor_consumed);
    if (descriptor_refused) {''','''    descriptor_prepared++;
    assert(!grant->info && !descriptor_consumed);
    if (descriptor_refused) {''')
p.write_text(s)
