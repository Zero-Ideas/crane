"""Local structural and selected semantic checks. Does not inspect or execute artifacts."""
from pathlib import Path
import copy, json, sys, tomllib
here = Path(__file__).resolve().parent
sys.path.insert(0, 'design-tools/spec-deps')
from jsonschema import Draft202012Validator

schema = json.loads((here/'package.schema.json').read_text(encoding='utf8'))
Draft202012Validator.check_schema(schema)
validator = Draft202012Validator(schema)

def read(path):
    with path.open('rb') as f:
        raw = f.read(262145)
    if len(raw) > 262144:
        raise ValueError('MANIFEST_SIZE')
    return tomllib.loads(raw.decode('utf8'))

def validate(doc):
    def bounded(value, depth=0):
        if depth > 16:
            raise ValueError('DEPTH')
        if isinstance(value, (dict, list)):
            for x in value.values() if isinstance(value, dict) else value:
                bounded(x, depth+1)
        elif not isinstance(value, (str, int)) or isinstance(value, int) and abs(value)>2**53-1:
            raise ValueError('VALUE_TYPE')
    bounded(doc)
    error = next(validator.iter_errors(doc), None)
    if error:
        raise ValueError('SCHEMA '+error.json_path+' '+error.validator)
    def require(ok, reason):
        if not ok:
            raise ValueError(reason)
    def unique(rows, group):
        ids = {x['id'] for x in rows}
        require(len(ids)==len(rows), 'DUPLICATE_'+group)
        return ids
    for name, ext in doc.get('extensions',{}).items():
        require(not ext['required'], 'UNSUPPORTED_EXTENSION '+name)
    install = doc['install']
    kind = install['kind']
    components = unique(doc.get('component',[]), 'COMPONENT')
    deps = unique(doc.get('dependency',[]), 'DEPENDENCY')
    require(not components or kind=='declarative','COMPONENT_KIND')
    require(not install.get('shortcuts') or 'launch' in doc,'SHORTCUT')
    require(('host' in install)==(kind=='addon') and
            (kind!='addon' or install['host'] in deps),'HOST')
    for c in doc.get('component',[]):
        require(not c['required'] or c['selected'],'REQUIRED_COMPONENT')
    for dep in doc.get('dependency',[]):
        require('component' not in dep or dep['component'] in components,'DEPENDENCY_COMPONENT')
    if 'launch' in doc:
        launch = doc['launch']
        require(launch['default_profile'] in unique(launch['profile'],'PROFILE'),'DEFAULT_PROFILE')
    targets = set()
    for a in doc.get('artifact',[]):
        require(a['arch']!='universal' or a['os']=='macos','ARCH')
        require(('libc' in a)==('min_libc' in a)==(a['os']=='linux'),'LIBC')
        part = a.get('component')
        require(part is None or part in components,'COMPONENT')
        key = (a['os'], a['arch'], a.get('libc'), part)
        require(key not in targets, 'DUPLICATE_TARGET')
        targets.add(key)
        if not part and kind in ('portable','declarative'):
            require(a.get('entry',install.get('entry')), 'NO_ENTRY')
        else:
            require('entry' not in a, 'UNEXPECTED_ENTRY')
    require(kind in ('portable','declarative') or 'entry' not in install, 'UNEXPECTED_ENTRY')
    for os,arch,libc,_ in targets:
        for part in components | {None}:
            require((os,arch,libc,part) in targets,'MISSING_TARGET')
    return True

def tests():
    base=read(here/'atlas.toml')
    assert validate(base)
    cases=[
        ('schema',2,'SCHEMA'),('release.allow_redistribution',False,'SCHEMA'),
        ('artifact.0.arch','universal','ARCH'),('artifact.1.arch','x64','DUPLICATE_TARGET'),
        ('artifact.2.file','dist/../other','SCHEMA'),('page.documentation','file:///bad','SCHEMA'),
        ('launch.default_profile','missing','DEFAULT_PROFILE'),
        ('launch.profile.1.id','standard','DUPLICATE_PROFILE'),
        ('install.kind','content','SCHEMA'),('package.new_key',True,'SCHEMA'),
        ('artifact.0.libc','glibc','LIBC'),('launch.profile.0.args','shell','SCHEMA'),
        ('extensions',{'org.test':dict(major=1,required=True,data={})},'UNSUPPORTED_EXTENSION'),
        ('extensions',{'org.test':dict(major=7,required=False,data={})},'OK'),
        ('page.accent','apricot','OK')]
    for path,value,expected in cases:
        doc=copy.deepcopy(base)
        target=doc
        *keys,last=path.split('.')
        for key in keys:
            target=target[int(key) if key.isdigit() else key]
        target[last]=value
        try:
            validate(doc)
            result='OK'
        except ValueError as exc:
            result=str(exc).split()[0]
        assert result==expected,(path,result,expected)
    print(len(cases)+1,'manifest cases passed')

if __name__=='__main__':
    try:
        if sys.argv[1:]==['--test']:
            tests()
        else:
            validate(read(Path(sys.argv[1]) if sys.argv[1:] else here/'atlas.toml'))
            print('Local manifest checks passed. Artifacts and signatures unchecked.')
    except (ValueError, OSError, RecursionError) as exc:
        sys.exit(str(exc))

