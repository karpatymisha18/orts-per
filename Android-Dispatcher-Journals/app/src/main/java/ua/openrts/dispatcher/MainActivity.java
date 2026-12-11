package ua.openrts.dispatcher;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Intent;
import android.database.Cursor;
import android.database.sqlite.SQLiteDatabase;
import android.database.sqlite.SQLiteOpenHelper;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.EditText;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import org.json.JSONArray;
import org.json.JSONException;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

public class MainActivity extends Activity {
    static class Journal {
        final String key, title;
        final String[] columns;
        Journal(String k, String t, String... c) { key=k; title=t; columns=c; }
    }

    private final Journal[] journals = new Journal[] {
        new Journal("timetable","Журнал руху поїздів і локомотивів","№ поїзда","Локомотив","Станція","Колія","План прибуття","План відправлення","Факт прибуття","Факт відправлення","Примітка"),
        new Journal("du46","ДУ-46 — журнал огляду колій, стрілок і пристроїв СЦБ","Дата","Час","Станція / перегін","Колія / стрілка","Пристрій СЦБ","Виявлена несправність / роботи","Початок","Закінчення","Відповідальний","Дозвіл / повідомлення","Примітка"),
        new Journal("du58","ДУ-58 — журнал диспетчерських розпоряджень","№ розпорядження","Дата","Час передачі","Кому передано","Текст розпорядження","Час повторення","Час виконання","Хто прийняв","Відмітка про виконання","Примітка"),
        new Journal("telegrams","Журнал телефонограм","№ телефонограми","Дата","Час","Станція / адресат","Передана / прийнята","Текст телефонограми","Хто передав","Хто прийняв","Час підтвердження","Примітка"),
        new Journal("du61","ДУ-61 — попередження","№ поїзда","Станція","Час","Машиніст","Текст попередження","Підпис","Примітка"),
        new Journal("trainsheets","Натурні листи","№ поїзда","Локомотив","Вагони","Маса, т","Довжина, м","Звідки","Куди","Примітка"),
        new Journal("stations","Станції та колії","Станція","Код","Колія","Призначення","Примітка"),
        new Journal("events","Журнал диспетчера","Час","Категорія","Подія","Поїзд","Примітка")
    };

    private Db db;
    private int selected = 0;
    private LinearLayout root, tabs, records;
    private EditText search;
    private TextView heading, count;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        db = new Db();
        buildScreen();
        render();
    }

    private int dp(float v) { return (int)(v * getResources().getDisplayMetrics().density + .5f); }
    private TextView label(String value, int size, boolean bold) {
        TextView t = new TextView(this);
        t.setText(value); t.setTextSize(size);
        if (bold) t.setTypeface(Typeface.DEFAULT, Typeface.BOLD);
        t.setTextColor(0xff17212b);
        return t;
    }
    private Button button(String text) {
        Button b = new Button(this); b.setText(text); b.setAllCaps(false); return b;
    }
    private void buildScreen() {
        root = new LinearLayout(this); root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(12),dp(8),dp(12),dp(8)); root.setBackgroundColor(0xfff3f6f9);
        setContentView(root);
        TextView appTitle=label("АРМ диспетчера — журнали",21,true);
        root.addView(appTitle,new LinearLayout.LayoutParams(-1,-2));
        TextView note=label("Автономний режим • дані зберігаються на пристрої",12,false);
        note.setTextColor(0xff526170); root.addView(note);
        LinearLayout actions=new LinearLayout(this); actions.setOrientation(LinearLayout.HORIZONTAL);
        Button imp=button("Імпорт CSV / ZIP"); imp.setOnClickListener(v->chooseImport());
        Button exp=button("Експорт ZIP"); exp.setOnClickListener(v->chooseExport());
        actions.addView(imp,new LinearLayout.LayoutParams(0,-2,1));
        actions.addView(exp,new LinearLayout.LayoutParams(0,-2,1)); root.addView(actions);
        HorizontalScrollView hsv=new HorizontalScrollView(this); hsv.setHorizontalScrollBarEnabled(false);
        tabs=new LinearLayout(this); tabs.setOrientation(LinearLayout.HORIZONTAL); hsv.addView(tabs);
        root.addView(hsv,new LinearLayout.LayoutParams(-1,-2));
        heading=label("",18,true); heading.setPadding(0,dp(8),0,0); root.addView(heading);
        count=label("",12,false); count.setTextColor(0xff526170); root.addView(count);
        search=new EditText(this); search.setSingleLine(true); search.setHint("Пошук у журналі…");
        root.addView(search,new LinearLayout.LayoutParams(-1,-2));
        search.addTextChangedListener(new android.text.TextWatcher() {
            public void beforeTextChanged(CharSequence s,int st,int c,int a){}
            public void onTextChanged(CharSequence s,int st,int before,int c){ renderRecords(); }
            public void afterTextChanged(android.text.Editable e){}
        });
        Button add=button("+ Додати запис");
        add.setOnClickListener(v->editRecord(null,-1));
        root.addView(add,new LinearLayout.LayoutParams(-1,-2));
        ScrollView scroll=new ScrollView(this);
        records=new LinearLayout(this); records.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(records); root.addView(scroll,new LinearLayout.LayoutParams(-1,0,1));
        TextView footer=label("Виконаний графік руху не включено. Журнал руху поїздів і локомотивів включено.",11,false);
        footer.setTextColor(0xff526170); footer.setPadding(0,dp(6),0,0); root.addView(footer);
        buildTabs();
    }
    private void buildTabs() {
        tabs.removeAllViews();
        for(int i=0;i<journals.length;i++){
            final int index=i; Button b=button(shortTitle(journals[i].key));
            b.setTextSize(12); b.setOnClickListener(v->{selected=index;search.setText("");buildTabs();render();});
            tabs.addView(b);
        }
    }
    private String shortTitle(String key) {
        switch(key){case "timetable":return "Рух поїздів";case "du46":return "ДУ-46";case "du58":return "ДУ-58";case "telegrams":return "Телефонограми";case "du61":return "ДУ-61";case "trainsheets":return "Натурні листи";case "stations":return "Станції";default:return "Події";}
    }
    private void render(){heading.setText(journals[selected].title);renderRecords();}
    private void renderRecords() {
        if(records==null)return;
        records.removeAllViews();
        Journal j=journals[selected];
        List<String[]> rows=db.rows(j.key);
        String q=search==null?"":search.getText().toString().toLowerCase(Locale.ROOT).trim();
        int shown=0;
        for(int i=0;i<rows.size();i++){
            String[] row=rows.get(i); StringBuilder all=new StringBuilder();
            for(String s:row)all.append(s).append(' ');
            if(!all.toString().toLowerCase(Locale.ROOT).contains(q))continue;
            final int rowId=i; final String[] copy=row;
            LinearLayout card=new LinearLayout(this); card.setOrientation(LinearLayout.VERTICAL);
            card.setPadding(dp(10),dp(8),dp(10),dp(6)); card.setBackgroundColor(0xffffffff);
            LinearLayout.LayoutParams cp=new LinearLayout.LayoutParams(-1,-2); cp.setMargins(0,dp(4),0,dp(4)); records.addView(card,cp);
            for(int c=0;c<j.columns.length;c++){
                String val=c<row.length?row[c]:"";
                if(!val.isEmpty()){
                    TextView line=label(j.columns[c]+":  "+val,14,false);
                    line.setPadding(0,dp(2),0,dp(2)); card.addView(line);
                }
            }
            LinearLayout ops=new LinearLayout(this); ops.setGravity(Gravity.END);
            Button edit=button("Змінити"); edit.setOnClickListener(v->editRecord(copy,rowId));
            Button del=button("Видалити"); del.setOnClickListener(v->new AlertDialog.Builder(this).setMessage("Видалити цей запис?").setNegativeButton("Скасувати",null).setPositiveButton("Видалити",(d,w)->{db.delete(j.key,rowId);renderRecords();}).show());
            ops.addView(edit);ops.addView(del);card.addView(ops);shown++;
        }
        count.setText("Записів: "+rows.size()+" • показано: "+shown);
        if(shown==0){TextView empty=label(q.isEmpty()?"Записів поки немає. Натисніть «Додати запис».":"Нічого не знайдено.",14,false);empty.setPadding(dp(8),dp(20),0,0);records.addView(empty);}
    }
    private void editRecord(String[] old,int index) {
        Journal j=journals[selected]; ScrollView sv=new ScrollView(this);
        LinearLayout fields=new LinearLayout(this);fields.setOrientation(LinearLayout.VERTICAL);fields.setPadding(dp(16),dp(8),dp(16),dp(8));sv.addView(fields);
        EditText[] inputs=new EditText[j.columns.length];
        for(int i=0;i<j.columns.length;i++){
            TextView l=label(j.columns[i],13,true);fields.addView(l);
            EditText e=new EditText(this);e.setTextSize(15);e.setMinLines(1);
            if(old!=null&&i<old.length)e.setText(old[i]);
            inputs[i]=e;fields.addView(e);
        }
        AlertDialog dialog=new AlertDialog.Builder(this).setTitle(old==null?"Новий запис":"Редагування запису").setView(sv)
            .setNegativeButton("Скасувати",null).setPositiveButton("Зберегти",null).create();
        dialog.setOnShowListener(x->dialog.getButton(-1).setOnClickListener(v->{
            String[] values=new String[inputs.length];for(int i=0;i<inputs.length;i++)values[i]=inputs[i].getText().toString();
            if(index<0)db.insert(j.key,values);else db.update(j.key,index,values);
            dialog.dismiss();renderRecords();
        }));
        dialog.show();
    }

    private void chooseImport() {
        Intent i=new Intent(Intent.ACTION_OPEN_DOCUMENT);i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");i.putExtra(Intent.EXTRA_MIME_TYPES,new String[]{"application/zip","application/x-zip-compressed","text/csv","text/comma-separated-values"});
        startActivityForResult(i,10);
    }
    private void chooseExport() {
        Intent i=new Intent(Intent.ACTION_CREATE_DOCUMENT);i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("application/zip");i.putExtra(Intent.EXTRA_TITLE,"ARM-Dispatcher-Offline-backup.zip");
        startActivityForResult(i,11);
    }
    @Override protected void onActivityResult(int request,int result,Intent data) {
        super.onActivityResult(request,result,data);
        if(result!=RESULT_OK||data==null||data.getData()==null)return;
        try {
            if(request==10){int n=importUri(data.getData());Toast.makeText(this,"Імпорт завершено. Рядків: "+n,Toast.LENGTH_LONG).show();renderRecords();}
            else if(request==11){exportUri(data.getData());Toast.makeText(this,"Резервну копію створено.",Toast.LENGTH_LONG).show();}
        } catch(Exception e){Toast.makeText(this,"Помилка: "+e.getMessage(),Toast.LENGTH_LONG).show();}
    }
    private int importUri(Uri uri) throws Exception {
        String name=displayName(uri).toLowerCase(Locale.ROOT);int total=0;
        if(name.endsWith(".zip")){
            try(ZipInputStream zin=new ZipInputStream(getContentResolver().openInputStream(uri),StandardCharsets.UTF_8)){
                ZipEntry entry;
                while((entry=zin.getNextEntry())!=null){
                    if(!entry.isDirectory()&&entry.getName().toLowerCase(Locale.ROOT).endsWith(".csv")){
                        ByteArrayOutputStream out=new ByteArrayOutputStream();byte[] buf=new byte[8192];int len;
                        while((len=zin.read(buf))>0)out.write(buf,0,len);
                        total+=importCsv(entry.getName(),new String(out.toByteArray(),StandardCharsets.UTF_8));
                    }
                    zin.closeEntry();
                }
            }
        } else if(name.endsWith(".csv")){
            try(InputStream in=getContentResolver().openInputStream(uri)){total+=importCsv(name,readAll(in));}
        } else throw new Exception("Потрібен CSV або ZIP із CSV-файлами.");
        return total;
    }
    private String displayName(Uri uri) {
        try(Cursor c=getContentResolver().query(uri,null,null,null,null)){
            if(c!=null&&c.moveToFirst()){int k=c.getColumnIndex(android.provider.OpenableColumns.DISPLAY_NAME);if(k>=0)return c.getString(k);}
        }catch(Exception ignored){} return uri.getLastPathSegment()==null?"":uri.getLastPathSegment();
    }
    private String readAll(InputStream in)throws Exception{
        ByteArrayOutputStream out=new ByteArrayOutputStream();byte[] b=new byte[8192];int n;while((n=in.read(b))>0)out.write(b,0,n);return new String(out.toByteArray(),StandardCharsets.UTF_8);
    }
    private int importCsv(String fileName,String csv)throws Exception{
        String base=fileName.substring(fileName.lastIndexOf('/')+1).toLowerCase(Locale.ROOT);
        Journal j=null;for(Journal x:journals)if(base.equals(x.key+".csv"))j=x;
        if(j==null)return 0;
        List<List<String>> parsed=parseCsv(csv);if(parsed.isEmpty())return 0;
        List<String> header=parsed.get(0);int[] map=new int[j.columns.length];Arrays.fill(map,-1);
        for(int c=0;c<j.columns.length;c++)for(int h=0;h<header.size();h++){
            String name=header.get(h).replace("\uFEFF","").trim();
            if(j.key.equals("timetable")){if(name.equals("Прибуття"))name="План прибуття";if(name.equals("Відправлення"))name="План відправлення";}
            if(j.columns[c].equalsIgnoreCase(name)){map[c]=h;break;}
        }
        int added=0;
        for(int r=1;r<parsed.size();r++){
            List<String> src=parsed.get(r);if(src.size()==1&&src.get(0).isEmpty())continue;
            String[] row=new String[j.columns.length];boolean any=false;
            for(int c=0;c<row.length;c++){row[c]=map[c]>=0&&map[c]<src.size()?src.get(map[c]):"";if(!row[c].isEmpty())any=true;}
            if(any){db.insert(j.key,row);added++;}
        }
        return added;
    }
    private List<List<String>> parseCsv(String input){
        List<List<String>> rows=new ArrayList<>();List<String> row=new ArrayList<>();StringBuilder cell=new StringBuilder();boolean quoted=false;
        for(int i=0;i<input.length();i++){
            char ch=input.charAt(i);
            if(quoted){if(ch=='"'){if(i+1<input.length()&&input.charAt(i+1)=='"'){cell.append('"');i++;}else quoted=false;}else cell.append(ch);}
            else if(ch=='"')quoted=true;
            else if(ch==','){row.add(cell.toString());cell.setLength(0);}
            else if(ch=='\n'){row.add(cell.toString().replace("\r",""));cell.setLength(0);rows.add(row);row=new ArrayList<>();}
            else cell.append(ch);
        }
        if(cell.length()>0||!row.isEmpty()){row.add(cell.toString().replace("\r",""));rows.add(row);}
        return rows;
    }
    private String csvCell(String value){String v=value==null?"":value;return "\""+v.replace("\"","\\"")+"\"";}
    private void exportUri(Uri uri)throws Exception{
        try(OutputStream raw=getContentResolver().openOutputStream(uri);ZipOutputStream zip=new ZipOutputStream(raw,StandardCharsets.UTF_8)){
            for(Journal j:journals){
                zip.putNextEntry(new ZipEntry(j.key+".csv"));
                StringBuilder csv=new StringBuilder();
                for(int c=0;c<j.columns.length;c++){if(c>0)csv.append(',');csv.append(csvCell(j.columns[c]));}csv.append("\r\n");
                for(String[] row:db.rows(j.key)){for(int c=0;c<j.columns.length;c++){if(c>0)csv.append(',');csv.append(csvCell(c<row.length?row[c]:""));}csv.append("\r\n");}
                zip.write(csv.toString().getBytes(StandardCharsets.UTF_8));zip.closeEntry();
            }
        }
    }

    private class Db extends SQLiteOpenHelper {
        Db(){super(MainActivity.this,"dispatcher_journals.db",null,1);}
        @Override public void onCreate(SQLiteDatabase d){d.execSQL("CREATE TABLE entries (id INTEGER PRIMARY KEY AUTOINCREMENT, journal TEXT NOT NULL, payload TEXT NOT NULL)");}
        @Override public void onUpgrade(SQLiteDatabase d,int oldVersion,int newVersion){}
        void insert(String key,String[] values){ContentValues cv=new ContentValues();cv.put("journal",key);cv.put("payload",new JSONArray(Arrays.asList(values)).toString());getWritableDatabase().insert("entries",null,cv);}
        void update(String key,int index,String[] values){List<Long> ids=ids(key);if(index<ids.size()){ContentValues cv=new ContentValues();cv.put("payload",new JSONArray(Arrays.asList(values)).toString());getWritableDatabase().update("entries",cv,"id=?",new String[]{String.valueOf(ids.get(index))});}}
        void delete(String key,int index){List<Long> ids=ids(key);if(index<ids.size())getWritableDatabase().delete("entries","id=?",new String[]{String.valueOf(ids.get(index))});}
        List<Long> ids(String key){List<Long> out=new ArrayList<>();try(Cursor c=getReadableDatabase().rawQuery("SELECT id FROM entries WHERE journal=? ORDER BY id",new String[]{key})){while(c.moveToNext())out.add(c.getLong(0));}return out;}
        List<String[]> rows(String key){List<String[]> out=new ArrayList<>();try(Cursor c=getReadableDatabase().rawQuery("SELECT payload FROM entries WHERE journal=? ORDER BY id",new String[]{key})){while(c.moveToNext()){try{JSONArray a=new JSONArray(c.getString(0));String[] r=new String[a.length()];for(int i=0;i<r.length;i++)r[i]=a.optString(i,"");out.add(r);}catch(JSONException ignored){}}}return out;}
    }
}
